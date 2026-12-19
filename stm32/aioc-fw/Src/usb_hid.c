#include <io.h>
#include "usb_hid.h"
#include "tusb.h"
#include "settings.h"
#include "usb_descriptors.h"

#define USB_HID_INOUT_REPORT_LEN  4
#define USB_HID_FEATURE_REPORT_LEN 6
_Static_assert(CFG_TUD_HID_EP_BUFSIZE >= USB_HID_INOUT_REPORT_LEN,"HID input report fits interrupt endpoint");
_Static_assert(CFG_TUD_HID_EP_BUFSIZE >= USB_HID_FEATURE_REPORT_LEN,"HID feature report fits control buffer");

static uint8_t buttonState = 0x00;
static volatile bool vcosState;
static bool reportPending;
static uint8_t gpioState = 0x00;
static uint8_t currentAddress = 0x0000;

static void MakeReport(uint8_t * buffer)
{
    /* TODO: Read the actual states of the GPIO input hardware pins. */
    buffer[0] = buttonState & 0x0F;
    buffer[1] = gpioState;
    buffer[2] = 0x00;
    buffer[3] = 0x00;
}

static bool SendReport(void)
{
    uint8_t reportBuffer[USB_HID_INOUT_REPORT_LEN];
    MakeReport(reportBuffer);

    return tud_hid_report(0, reportBuffer, sizeof(reportBuffer));
}

// Invoked when received GET_REPORT control request
// Application must fill buffer report's content and return its length.
// Return zero will cause the stack to STALL request
uint16_t tud_hid_get_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t* buffer, uint16_t reqlen)
{
    (void) itf;
    (void) report_id;
    (void) buffer;
    (void) reqlen;

    switch (report_type) {
        case HID_REPORT_TYPE_INPUT:
            TU_ASSERT(reqlen >= USB_HID_INOUT_REPORT_LEN, 0);

            MakeReport(buffer);
            return USB_HID_INOUT_REPORT_LEN;

        case HID_REPORT_TYPE_FEATURE:
            TU_ASSERT(reqlen >= USB_HID_FEATURE_REPORT_LEN, 0);
            uint32_t data = 0;
            Settings_RegRead(currentAddress, &data);

            buffer[0] = 0x00;
            buffer[1] = currentAddress;
            buffer[2] = (uint8_t) (data >> 0);
            buffer[3] = (uint8_t) (data >> 8);
            buffer[4] = (uint8_t) (data >> 16);
            buffer[5] = (uint8_t) (data >> 24);

            return USB_HID_FEATURE_REPORT_LEN;

        default:
            TU_BREAKPOINT();
            break;
    }

    return 0;
}

// Invoked when received SET_REPORT control request
void tud_hid_set_report_cb(uint8_t itf, uint8_t report_id, hid_report_type_t report_type, uint8_t const* buffer, uint16_t bufsize)
{
    (void) itf;
    (void) report_id;

    switch (report_type) {
        case HID_REPORT_TYPE_OUTPUT:
            TU_ASSERT(bufsize == USB_HID_INOUT_REPORT_LEN, /* */);

            /* Output report, emulate CM108 behaviour */
            if ((buffer[0] & 0xC0) == 0) {
                uint8_t gpioChange = gpioState ^ buffer[1];
                gpioState = buffer[1];
                IO_SetHID(gpioState);

                /* The CM108 sends an input report via the HID interrupt endpoint to the host,
                 * whenever something changes (e.g. GPIO). Currently, this is only the case, whenever
                 * the host changes the GPIO state (since the GPIOs are hardwired as output).
                 * In the future, we might also support GPIO as input for other purposes. In that
                 * case, we might need some kind of interrupt mechanism to detect changes on the GPIOs.
                 * However some GPIOs might be shared (e.g. with UART), so we need to find a way to
                 * only enable the external GPIO interrupts, if the host actually has opened the HID
                 * interrupt pipe.
                 */
                if (gpioChange) {
                    reportPending = true;
                }
            }
            break;

        case HID_REPORT_TYPE_FEATURE:
            TU_ASSERT(bufsize == USB_HID_FEATURE_REPORT_LEN, /* */);
            uint8_t ctrlWord = ((((uint8_t)  buffer[0]) <<  0) );
            uint8_t address =  ((((uint8_t)  buffer[1]) <<  0) );
            uint32_t data = (   (((uint32_t) buffer[2]) <<  0) |
                                (((uint32_t) buffer[3]) <<  8) |
                                (((uint32_t) buffer[4]) << 16) |
                                (((uint32_t) buffer[5]) << 24) );



            if (ctrlWord & 0x10UL) {
                Settings_Default();
            }

            if (ctrlWord & 0x40UL) {
                Settings_Recall();
            }

            if (ctrlWord & 0x01UL) {
                /* Write strobe */
                Settings_RegWrite(address, data);
            }

            if (ctrlWord & 0x80UL) {
                Settings_Store();
            }

            if (ctrlWord & 0x20UL) {
                IO_Shutdown();
                /* Reboot */
                while(1) {
                    /* Let IWDG expire for rebooting */
                }
            }
            currentAddress = address;
            break;

        default:
            TU_BREAKPOINT();
            break;
    }
}


void USB_HIDInit(void) {}

void USB_HIDSetVCOS(bool active) { vcosState = active; }
void USB_HIDReset(void) { gpioState=0; vcosState=false; buttonState=0; reportPending=true; IO_SetHID(0); }
void USB_HIDTask(void) {
    uint32_t input = IO_IN_GPIO->IDR;
    uint32_t active = (!(input & IO_IN_PIN_1) ? 0x10000UL : 0) |
                      (!(input & IO_IN_PIN_2) ? 0x20000UL : 0) |
                      (vcosState ? 0x1000000UL : 0);
    uint8_t buttons=0;
    for (unsigned i=0;i<4;i++) if (settingsRegMap[SETTINGS_REG_CM108_IOMUX0+i] & active) buttons |= 1U<<i;
    if (buttons != buttonState) { buttonState=buttons; reportPending=true; }
    if (reportPending && tud_hid_ready() && SendReport()) reportPending=false;
}
