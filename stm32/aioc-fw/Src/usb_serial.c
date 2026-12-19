#include "io.h"
#include "usb_serial.h"
#include "stm32f3xx_hal.h"
#include "aioc.h"
#include "tusb.h"
#include "led.h"
#include "settings.h"
#include "device/usbd_pvt.h"
#include "usb_descriptors.h"

#define RING_SIZE 512U
#define RING_MASK (RING_SIZE-1U)
#define RX_RING_SIZE 1024U /* replaces app + TinyUSB TX FIFO capacity */
#define RX_RING_MASK (RX_RING_SIZE-1U)
static uint8_t txbuf[RING_SIZE], rxbuf[RX_RING_SIZE];
static volatile uint16_t txhead, txtail, rxhead, rxtail;
_Static_assert(CFG_TUD_CDC_TX_BUFSIZE>=2U*CFG_TUD_CDC_EP_BUFSIZE,"Explicit CDC flush must not be auto-triggered by a full queue");
static bool serialEnabled;
static bool cdcInFlight, cdcNeedZLP;
static uint16_t cdcLastCount;
/* CDC 0.17 assumes a 64-byte FS bulk MPS for automatic ZLPs. At 32 B,
 * track the one packet that we explicitly flush. If a burst ends on an
 * exact packet boundary, use TinyUSB's own endpoint API to send the ZLP. */
static void cdc_send(bool terminateFullPacket) {
    cdcNeedZLP |= terminateFullPacket;
    if (!serialEnabled || !tud_ready() || cdcInFlight) return;
    if (usbd_edpt_busy(0,EPNUM_CDC_0_IN)) return;
    if (tud_cdc_n_write_available(0) != CFG_TUD_CDC_TX_BUFSIZE) {
        cdcLastCount=tud_cdc_n_write_flush(0);
        cdcInFlight=cdcLastCount!=0;
        if (cdcInFlight) cdcNeedZLP=false;
        return;
    }
    uint16_t t=rxtail, count=(uint16_t)(rxhead-t);
    if (count>CFG_TUD_CDC_EP_BUFSIZE) count=CFG_TUD_CDC_EP_BUFSIZE;
    if (count) {
        uint8_t packet[CFG_TUD_CDC_EP_BUFSIZE];
        uint16_t first=RX_RING_SIZE-(t&RX_RING_MASK);
        if (first>count) first=count;
        uint8_t const *data=rxbuf+(t&RX_RING_MASK);
        if (count>first) {
            memcpy(packet,data,first);
            memcpy(packet+first,rxbuf,count-first);
            data=packet;
        }
        /* Never queue bytes while an earlier transfer is outstanding. */
        uint32_t sent=tud_cdc_n_write(0,data,count);
        if (sent) {
            __DMB(); rxtail=t+sent;
            uint32_t flushed=tud_cdc_n_write_flush(0);
            cdcLastCount=flushed;
            cdcInFlight=flushed!=0;
            if (cdcInFlight) cdcNeedZLP=false;
            /* In normal task context the claim cannot fail: no other writer
               or transfer is active. If reset/suspend arrived meanwhile,
               the stack still owns the queued bytes; retry flush on resume. */
        }
    } else if (cdcNeedZLP) {
        if (usbd_edpt_claim(0,EPNUM_CDC_0_IN)) {
            cdcLastCount=0;
            cdcInFlight=usbd_edpt_xfer(0,EPNUM_CDC_0_IN,NULL,0);
            if (cdcInFlight) cdcNeedZLP=false;
        }
    }
}
static void start_uart(void) {
    uint32_t irq=__get_PRIMASK(); __disable_irq();
    if (txhead != txtail) {
        IO_SetUART(true);
        USB_SERIAL_UART->ICR=USART_ICR_TCCF;
        USB_SERIAL_UART->CR1 |= USART_CR1_TE | USART_CR1_TXEIE | USART_CR1_TCIE;
    }
    __set_PRIMASK(irq);
}
void USB_SERIAL_UART_IRQ(void) {
    uint32_t isr=USB_SERIAL_UART->ISR;
    uint32_t cr1=USB_SERIAL_UART->CR1;
    if ((isr & USART_ISR_TXE) && (cr1 & USART_CR1_TXEIE)) {
        if (txtail != txhead) {
            USB_SERIAL_UART->TDR=txbuf[txtail & RING_MASK];
            txtail++;
            LED_MODE(1, LED_MODE_FASTPULSE);
        } else {
            USB_SERIAL_UART->CR1 &= ~USART_CR1_TXEIE;
        }
    }
    if ((isr & USART_ISR_TC) && (USB_SERIAL_UART->CR1 & USART_CR1_TCIE) &&
        txtail == txhead && !(USB_SERIAL_UART->CR1 & USART_CR1_TXEIE)) {
        USB_SERIAL_UART->ICR=USART_ICR_TCCF;
        USB_SERIAL_UART->CR1 &= ~(USART_CR1_TE|USART_CR1_TCIE);
        IO_SetUART(false);
    }
    if (isr & USART_ISR_RXNE) {
        uint8_t c=USB_SERIAL_UART->RDR;
        uint8_t ignore=(settingsRegMap[SETTINGS_REG_SERIAL_CTRL] >> 16)&3;
        if (!(IO_PTTStatus() & ignore)) {
            if ((uint16_t)(rxhead-rxtail) < RX_RING_SIZE) {
                rxbuf[rxhead & RX_RING_MASK]=c;
                __DMB(); rxhead++;
                LED_MODE(0, LED_MODE_FASTPULSE);
            } else settingsRegMap[EXP2_REG_UART_DROP]++;
        }
    }
    if (isr & USART_ISR_RTOF) USB_SERIAL_UART->ICR=USART_ICR_RTOCF;
    if (isr & USART_ISR_ORE) { USB_SERIAL_UART->ICR=USART_ICR_ORECF; settingsRegMap[EXP2_REG_UART_DROP]++; }
    if (isr & (USART_ISR_FE|USART_ISR_NE|USART_ISR_PE)) {
        uint32_t clear=0;
        if (isr & USART_ISR_FE) clear|=USART_ICR_FECF;
        if (isr & USART_ISR_NE) clear|=USART_ICR_NCF;
        if (isr & USART_ISR_PE) clear|=USART_ICR_PECF;
        USB_SERIAL_UART->ICR=clear; settingsRegMap[EXP2_REG_UART_DROP]++;
    }
}
void tud_cdc_rx_cb(uint8_t itf) { (void)itf; }
void tud_cdc_tx_complete_cb(uint8_t itf) {
    if (itf) return;
    bool full=cdcInFlight && cdcLastCount==CFG_TUD_CDC_EP_BUFSIZE;
    cdcInFlight=false; cdcLastCount=0;
    cdc_send(full);
}
void tud_cdc_line_coding_cb(uint8_t itf, cdc_line_coding_t const* lc) {
    if (itf || lc->bit_rate < 300 || lc->bit_rate > 4500000 ||
        lc->data_bits != 8 || lc->parity > 2 || lc->stop_bits > 2) return;
    uint32_t irq=__get_PRIMASK(); __disable_irq();
    /* Abort old UART transaction before changing baud / format. */
    USB_SERIAL_UART->CR1 &= ~(USART_CR1_UE|USART_CR1_TE|USART_CR1_TXEIE|USART_CR1_TCIE);
    txhead=txtail=rxhead=rxtail=0; IO_SetUART(false);
    USB_SERIAL_UART->BRR=(HAL_RCCEx_GetPeriphCLKFreq(USB_SERIAL_UART_PERIPHCLK)+lc->bit_rate/2)/lc->bit_rate;
    USB_SERIAL_UART->CR1 &= ~(USART_CR1_PCE|USART_CR1_PS|USART_CR1_M|USART_CR1_M0);
    if (lc->parity) USB_SERIAL_UART->CR1 |= (lc->parity==1 ? UART_PARITY_ODD : UART_PARITY_EVEN) | UART_WORDLENGTH_9B;
    USB_SERIAL_UART->CR2 = (USB_SERIAL_UART->CR2 & ~USART_CR2_STOP) |
        (lc->stop_bits==1 ? UART_STOPBITS_1_5 : lc->stop_bits==2 ? UART_STOPBITS_2 : UART_STOPBITS_1);
    USB_SERIAL_UART->CR1 |= USART_CR1_UE;
    __set_PRIMASK(irq);
}
void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) { if (!itf) { settingsRegMap[EXP2_REG_CDC_RAW]=(dtr?1U:0U)|(rts?2U:0U); settingsRegMap[EXP2_REG_CDC_EVENTS]++; IO_SetSerial(dtr,rts); } }
void USB_SerialInit(void)
{
    /* Set up GPIO */
    __HAL_RCC_GPIOA_CLK_ENABLE();
    GPIO_InitTypeDef SerialGpio;
    SerialGpio.Pin = (USB_SERIAL_UART_PIN_TX | USB_SERIAL_UART_PIN_RX);
    SerialGpio.Mode = GPIO_MODE_AF_PP;
    SerialGpio.Pull = GPIO_PULLUP;
    SerialGpio.Speed = GPIO_SPEED_FREQ_LOW;
    SerialGpio.Alternate = GPIO_AF7_USART1;
    HAL_GPIO_Init(USB_SERIAL_UART_GPIO, &SerialGpio);

    /* Errata 2.11.5 When PCLK is selected as clock source for USART1, PCLK1 is used instead of PCLK2.
     *  To reach 9 Mbaud, System Clock (SYSCLK) should be selected as USART1 clock source. */
    RCC_PeriphCLKInitTypeDef PeriphClk = {
        .PeriphClockSelection = RCC_PERIPHCLK_USART1,
        .Usart1ClockSelection = RCC_USART1CLKSOURCE_SYSCLK
    };

    HAL_StatusTypeDef status = HAL_RCCEx_PeriphCLKConfig(&PeriphClk);
    TU_ASSERT(status == HAL_OK, /**/);

    /* Initialize UART */
    __HAL_RCC_USART1_CLK_ENABLE();
    USB_SERIAL_UART->CR1 = USART_CR1_RTOIE | UART_OVERSAMPLING_16 | UART_WORDLENGTH_8B
            | UART_PARITY_NONE | USART_CR1_RXNEIE | UART_MODE_RX; /* Enable receiver only, transmitter will be enabled on-demand */
    USB_SERIAL_UART->CR2 = UART_RECEIVER_TIMEOUT_ENABLE | UART_STOPBITS_1;
    USB_SERIAL_UART->CR3 = USART_CR3_EIE;
    USB_SERIAL_UART->BRR = (HAL_RCCEx_GetPeriphCLKFreq(USB_SERIAL_UART_PERIPHCLK) + USB_SERIAL_UART_DEFBAUD/2) / USB_SERIAL_UART_DEFBAUD;
    USB_SERIAL_UART->RTOR = ((uint32_t) USB_SERIAL_UART_RXTIMEOUT << USART_RTOR_RTO_Pos) & USART_RTOR_RTO_Msk;
    USB_SERIAL_UART->CR1 |= USART_CR1_UE;

    /* Enable interrupt */
    NVIC_SetPriority(USART1_IRQn, AIOC_IRQ_PRIO_SERIAL);
    NVIC_EnableIRQ(USART1_IRQn);
    USB_SerialSetEnabled(false);
}


void USB_SerialResetTransfer(void) { cdcInFlight=cdcNeedZLP=false; cdcLastCount=0; }

void USB_SerialSetEnabled(bool enabled) {
    uint32_t irq=__get_PRIMASK(); __disable_irq();
    serialEnabled=enabled;
    if (!enabled) {
        USB_SERIAL_UART->CR1 &= ~(USART_CR1_TE|USART_CR1_TXEIE|USART_CR1_TCIE|USART_CR1_RXNEIE);
        txhead=txtail=rxhead=rxtail=0;
            IO_SetUART(false);
        settingsRegMap[EXP2_REG_CDC_RAW]=0;
        IO_SetSerial(false,false);
    } else {
        /* discard an old byte from a disconnected host session */
        if (USB_SERIAL_UART->ISR & USART_ISR_RXNE) (void)USB_SERIAL_UART->RDR;
        USB_SERIAL_UART->ICR=USART_ICR_ORECF|USART_ICR_RTOCF;
        USB_SERIAL_UART->CR1 |= USART_CR1_RXNEIE;
    }
    __set_PRIMASK(irq);
}
void USB_SerialTask(void) {
    if (!serialEnabled || !tud_ready()) return;
    /* Fetch bounded chunks from USB in task context. Publish head only after copy. */
    uint16_t h=txhead;
    uint32_t free=RING_SIZE-(uint16_t)(h-txtail);
    uint32_t span=RING_SIZE-(h&RING_MASK);
    uint32_t n=free < span ? free:span;
    if (n && tud_cdc_n_available(0)) {
        uint32_t got=tud_cdc_n_read(0, txbuf+(h&RING_MASK), n);
        __DMB(); txhead=h+got;
        if (got) start_uart();
    }
    cdc_send(false);
}
/* Existing CDC notifications were disabled in upstream 1.4.1. */
bool USB_SerialSendLineState(uint8_t lineState) { (void)lineState; return true; }
