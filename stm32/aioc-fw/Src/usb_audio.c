#include <io.h>
#include "usb_audio.h"
#include "stm32f3xx_hal.h"
#include "aioc.h"
#include "tusb.h"
#include "usb.h"
#include "cos.h"
#include <math.h>
#include "tx_dsp.h"
#include "audio_fifo_fast.h"

/* The one and only supported sample rate */
#define DEFAULT_SAMPLE_RATE   	48000
/* This is feedback average responsivity with a denominator of 65536 */
#define SPEAKER_FEEDBACK_AVG    32
/* This is buffer level average responsivity with a denominator of 65536 */
#define SPEAKER_BUFFERLVL_AVG   2048
/* This is the amount of buffer level to feedback coupling with a denominator of 65536 to prevent buffer drift */
#define SPEAKER_BUFLVL_FB_DIV 2048
/* We try to stay on this target with the buffer level */
#define SPEAKER_BUFFERLVL_TARGET (4U * ((speakerSampleFreq * 6U + 999U)/1000U)) /* 6 ms, stereo PCM frames */


typedef enum {
    SAMPLERATE_48000, /* The high-quality default */
    SAMPLERATE_32000, /* For completeness sake, support 32 kHz as well */
    SAMPLERATE_24000, /* Just half of 48 kHz */
    SAMPLERATE_22050, /* For APRSdroid support. NOTE: Has approx. 90 ppm of clock frequency error (ca. 22052 Hz) */
    SAMPLERATE_16000, /* On ARM platforms, direwolf will by default, divide configured sample rate by 3, thus support 16 kHz */
    SAMPLERATE_12000, /* Just a quarter of 48 kHz */
    SAMPLERATE_11025, /* NOTE: Has approx. 90 ppm of clock frequency error (ca. 11026 Hz) */
    SAMPLERATE_8000,
    SAMPLERATE_COUNT /* Has to be last element */
} samplerate_t;

typedef enum {
    STATE_OFF,
    STATE_START,
    STATE_RUN,
    STATE_DRAIN
} state_t;

/* Various state variables. N+1 because 0 is always the master channel */
static volatile bool microphoneMute[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX + 1];
static volatile bool speakerMute[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];
static int16_t microphoneLogVolume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX + 1] = { [0 ... CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX] = 0 }; /* in dB */
static int16_t speakerLogVolume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1] = { [0 ... CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX] = 0 }; /* in dB */
static volatile uint16_t microphoneLinVolume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX + 1] = { [0 ... CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX] = 65535 }; /* 0.16 format */
static volatile uint16_t speakerLinVolume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1] = { [0 ... CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX] = 65535 }; /* 0.16 format */
static uint32_t microphoneSampleFreq = DEFAULT_SAMPLE_RATE; /* Current (requested) sample rate */
static uint32_t speakerSampleFreq = DEFAULT_SAMPLE_RATE; /* Current (requested) sample rate */
static uint64_t speakerFeedbackAvg; /* 32.32 format */
static uint32_t speakerFeedbackMin;
static uint32_t speakerFeedbackMax;
static volatile uint32_t speakerBufferLvlAvg; /* 16.16 format */
static uint16_t speakerBufferLvlMin;
static uint16_t speakerBufferLvlMax;
static volatile uint32_t microphoneSampleFreqCfg; /* Actual configured sample rate in the timer hardware. May be different from requested for odd sample rates */
static volatile uint32_t speakerSampleFreqCfg; /* Actual configured sample rate in the timer hardware. May be different from requested for odd sample rates */
static volatile state_t microphoneState = STATE_OFF;
static volatile state_t speakerState = STATE_OFF;

static audio_control_range_4_n_t(SAMPLERATE_COUNT) sampleFreqRng = {
    .wNumSubRanges = SAMPLERATE_COUNT,
    .subrange = {
        [SAMPLERATE_48000] = {.bMin = 48000, .bMax = 48000, .bRes = 0},
        [SAMPLERATE_32000] = {.bMin = 32000, .bMax = 32000, .bRes = 0},
        [SAMPLERATE_24000] = {.bMin = 24000, .bMax = 24000, .bRes = 0},
        [SAMPLERATE_22050] = {.bMin = 22050, .bMax = 22050, .bRes = 0},
        [SAMPLERATE_16000] = {.bMin = 16000, .bMax = 16000, .bRes = 0},
        [SAMPLERATE_12000] = {.bMin = 12000, .bMax = 12000, .bRes = 0},
        [SAMPLERATE_11025] = {.bMin = 11025, .bMax = 11025, .bRes = 0},
        [SAMPLERATE_8000]  = {.bMin =  8000, .bMax =  8000, .bRes = 0},
    }
};

/* Prototypes of static functions */
static void Timer_ADC_Init(void);
static void Timer_DAC_Init(void);
static void ADC_Init(void);
static void DAC_Init(void);
static void RX_Config(usb_audio_rxgain_t rxGain);
static void TX_Config(usb_audio_txboost_t txBoost);
static TxDelay delayLine;
#define AIOC_TX_FIFO_BYTES 2048U
#define AIOC_RX_FIFO_BYTES 1024U
static uint8_t txBuffer[AIOC_TX_FIFO_BYTES] __attribute__((aligned(4)));
static uint8_t rxBuffer[AIOC_RX_FIFO_BYTES] __attribute__((aligned(4)));
static audio_ring_t txFIFO={.buffer=txBuffer,.depth=AIOC_TX_FIFO_BYTES};
static audio_ring_t rxFIFO={.buffer=rxBuffer,.depth=AIOC_RX_FIFO_BYTES};
static uint8_t rxPacket[CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX] __attribute__((aligned(4)));
static uint8_t rxBlackout;
_Static_assert(CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ >= 2U*CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX,
               "Two maximum OUT packets must fit in USB staging");
_Static_assert(CFG_TUD_AUDIO_FUNC_1_EP_IN_SW_BUF_SZ >= CFG_TUD_AUDIO_FUNC_1_EP_IN_SZ_MAX,
               "One maximum IN packet must fit in USB staging");
_Static_assert((AIOC_TX_FIFO_BYTES & (AIOC_TX_FIFO_BYTES-1))==0,"TX FIFO power of two");
_Static_assert(AIOC_TX_FIFO_BYTES >= 4U*((DEFAULT_SAMPLE_RATE*6U+999U)/1000U) + CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX, "TX FIFO target plus one maximum USB packet must fit");
_Static_assert((AIOC_RX_FIFO_BYTES & (AIOC_RX_FIFO_BYTES-1))==0,"RX FIFO power of two");
static volatile uint32_t txEmptyRun, rxDropRun;
static uint32_t lastPacketCycle, fbBase, fbPrevCycle;
static volatile bool fbPrimed;
static uint16_t closingCount, closingIndex;
static volatile uint32_t pendingFeedback;
static volatile bool feedbackPending;
static uint32_t txHold, txHoldReload, drainRemaining, rxHold, rxHoldReload;
static uint8_t txMixMode;
static bool txActive, rxActive, resumeTX, resumeRX;
static bool underrunActive;
static volatile uint32_t adcCycles, dacCycles;
static bool valid_rate(uint32_t r) {
    switch (r) { case 48000: case 32000: case 24000: case 22050:
        case 16000: case 12000: case 11025: case 8000: return true;
        default: return false; }
}
static void set_vptt(bool active) {
    if (txActive != active) {
        txActive=active;
        if (active) settingsRegMap[EXP2_REG_VPTT_COUNT]++;
        IO_SetVPTT(active);
    }
}
static void set_vcos(bool active) {
    if (rxActive != active) {
        rxActive=active;
        uint32_t irq=__get_PRIMASK(); __disable_irq();
        if (active) settingsRegMap[SETTINGS_REG_INFO_AIOC0] |= SETTINGS_REG_INFO_AIOC0_VCOSSTATE_MASK;
        else settingsRegMap[SETTINGS_REG_INFO_AIOC0] &= ~SETTINGS_REG_INFO_AIOC0_VCOSSTATE_MASK;
        __set_PRIMASK(irq);
        COS_VirtualSetState(active);
    }
}
static void reset_tx(void) {
    NVIC_DisableIRQ(TIM6_DAC1_IRQn);
    NVIC_ClearPendingIRQ(TIM6_DAC1_IRQn);
    speakerState=STATE_OFF; txHold=drainRemaining=0; underrunActive=false; txEmptyRun=0; lastPacketCycle=0; fbPrimed=false;
    closingIndex=closingCount=0; feedbackPending=false;
    audio_ring_clear(&txFIFO);
    TXDelay_Reset(&delayLine,0);
    settingsRegMap[EXP2_REG_DELAY_SAMPLES]=0;
    set_vptt(false);
    if (!SETTINGS_GET(SETTINGS_REG_FOXHUNT_CTRL, INTERVAL)) DAC1->DHR12L1=32768;
}
static void start_tx(void) {
    reset_tx();
    /* Do not clear the USB staging here: the first packet may already have
       arrived after TinyUSB opened the endpoint. The app ring is empty. */
    uint32_t ms=settingsRegMap[EXP2_REG_PREKEY_MS];
    if (ms>EXP2_MAX_PREKEY_MS) ms=EXP2_MAX_PREKEY_MS;
    if (!IO_VPTTMask() || SETTINGS_GET(SETTINGS_REG_FOXHUNT_CTRL, INTERVAL)) ms=0;
    TXDelay_Reset(&delayLine,(speakerSampleFreqCfg*ms+999U)/1000U);
    settingsRegMap[EXP2_REG_DELAY_SAMPLES]=delayLine.length;
    txHoldReload=TXHoldSamples(speakerSampleFreqCfg,settingsRegMap[SETTINGS_REG_VPTT_TIMCTRL],delayLine.length);
    txMixMode=settingsRegMap[EXP2_REG_TX_MIX]<=2?settingsRegMap[EXP2_REG_TX_MIX]:0;
    speakerState=STATE_START;
    settingsRegMap[EXP2_REG_FIFO_TARGET]=SPEAKER_BUFFERLVL_TARGET;
    settingsRegMap[EXP2_REG_FIFO_CAPACITY]=AIOC_TX_FIFO_BYTES;
}
static void reset_rx(void) {
    NVIC_DisableIRQ(ADC1_2_IRQn);
    NVIC_ClearPendingIRQ(ADC1_2_IRQn);
    microphoneState=STATE_OFF; rxHold=0; rxDropRun=0; set_vcos(false);
    audio_ring_clear(&rxFIFO); rxBlackout=0;
}
static void start_rx(void) {
    reset_rx();
    rxHoldReload=TXHoldSamples(microphoneSampleFreqCfg,settingsRegMap[SETTINGS_REG_VCOS_TIMCTRL],0);
    microphoneState=STATE_START;
}
void USB_AudioStop(bool resumable) {
    resumeTX = resumable && (speakerState==STATE_START || speakerState==STATE_RUN);
    resumeRX = resumable && (microphoneState==STATE_START || microphoneState==STATE_RUN);
    if (speakerState!=STATE_OFF) settingsRegMap[EXP2_REG_TX_ABORT]++;
    reset_tx(); reset_rx();
    settingsRegMap[SETTINGS_REG_INFO_AUDIO0] &= ~(SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_MASK|SETTINGS_REG_INFO_AUDIO0_RECSTATE_MASK);
}
void USB_AudioResume(void) {
    if (resumeTX) { tud_audio_clear_ep_out_ff(); start_tx(); }
    if (resumeRX) { tud_audio_clear_ep_in_ff(); start_rx(); }
    resumeTX=resumeRX=false;
}


//--------------------------------------------------------------------+
// Application Callback API Implementations
//--------------------------------------------------------------------+

// Invoked when audio class specific set request received for an entity
bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const * p_request, uint8_t *pBuff)
{
  (void) rhport;

  // Page 91 in UAC2 specification
  uint8_t channelNum = TU_U16_LOW(p_request->wValue);
  uint8_t ctrlSel = TU_U16_HIGH(p_request->wValue);
  uint8_t itf = TU_U16_LOW(p_request->wIndex);
  uint8_t entityID = TU_U16_HIGH(p_request->wIndex);

  TU_ASSERT(itf == ITF_NUM_AUDIO_CONTROL);

  // We do not support any set range requests here, only current value requests
  TU_VERIFY(p_request->bRequest == AUDIO_CS_REQ_CUR);

  if ( entityID == AUDIO_CTRL_ID_MIC_FUNIT )
  {
    TU_VERIFY(channelNum <= CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX);
    switch ( ctrlSel )
    {
      case AUDIO_FU_CTRL_MUTE:
        // Request uses format layout 1
        TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_1_t));

        microphoneMute[channelNum] = ((audio_control_cur_1_t*) pBuff)->bCur;

        /* Update debug register */
        settingsRegMap[SETTINGS_REG_INFO_AUDIO0] =  (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~(SETTINGS_REG_INFO_AUDIO0_RECMUTE0_MASK | SETTINGS_REG_INFO_AUDIO0_RECMUTE1_MASK)) \
                                                | (microphoneMute[0] ? SETTINGS_REG_INFO_AUDIO0_RECMUTE0_MASK : 0) \
                                                | (microphoneMute[1] ? SETTINGS_REG_INFO_AUDIO0_RECMUTE1_MASK : 0);

        TU_LOG2("    Set Mute: %d of channel: %u\r\n", microphoneMute[channelNum], channelNum);
      return true;

      case AUDIO_FU_CTRL_VOLUME:
        // Request uses format layout 2
        TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_2_t));

        microphoneLogVolume[channelNum] = ((audio_control_cur_2_t*) pBuff)->bCur;
        if (microphoneLogVolume[channelNum] > 0) microphoneLogVolume[channelNum] = 0;
        double logVolume = (double)microphoneLogVolume[channelNum] / 256; /* format is 7.8 fixed point */
        microphoneLinVolume[channelNum] = (microphoneLogVolume[channelNum] != INT16_MIN) ?
                (uint16_t) (65535 * pow(10, logVolume/20) + 0.5) : 0; /* log to linear with rounding */

        settingsRegMap[SETTINGS_REG_INFO_AUDIO3] = ((((uint32_t) microphoneLinVolume[0]) << SETTINGS_REG_INFO_AUDIO3_RECVOL0_OFFS) & SETTINGS_REG_INFO_AUDIO3_RECVOL0_MASK) \
                                               | ((((uint32_t) microphoneLinVolume[1]) << SETTINGS_REG_INFO_AUDIO3_RECVOL1_OFFS) & SETTINGS_REG_INFO_AUDIO3_RECVOL1_MASK);

        TU_LOG2("    Set Volume: %u.%u dB of channel: %u\r\n", microphoneLogVolume[channelNum] / 256, microphoneLogVolume[channelNum] % 256, channelNum);
      return true;

        // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
      return false;
    }
  }

  if ( entityID == AUDIO_CTRL_ID_SPK_FUNIT )
  {
    TU_VERIFY(channelNum <= CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX);
    switch ( ctrlSel )
    {
      case AUDIO_FU_CTRL_MUTE:
        // Request uses format layout 1
        TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_1_t));

        speakerMute[channelNum] = ((audio_control_cur_1_t*) pBuff)->bCur;

        /* Update debug register */
        settingsRegMap[SETTINGS_REG_INFO_AUDIO0] =  (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~(SETTINGS_REG_INFO_AUDIO0_PLAYMUTE0_MASK | SETTINGS_REG_INFO_AUDIO0_PLAYMUTE1_MASK)) \
                                                | (speakerMute[0] ? SETTINGS_REG_INFO_AUDIO0_PLAYMUTE0_MASK : 0) \
                                                | (speakerMute[1] ? SETTINGS_REG_INFO_AUDIO0_PLAYMUTE1_MASK : 0);

        TU_LOG2("    Set Mute: %d of channel: %u\r\n", speakerMute[channelNum], channelNum);

      return true;

      case AUDIO_FU_CTRL_VOLUME:
        // Request uses format layout 2
        TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_2_t));

        speakerLogVolume[channelNum] = ((audio_control_cur_2_t*) pBuff)->bCur;
        if (speakerLogVolume[channelNum] > 0) speakerLogVolume[channelNum] = 0;
        double logVolume = (double) speakerLogVolume[channelNum] / 256; /* format is 7.8 fixed point */
        speakerLinVolume[channelNum] = (speakerLogVolume[channelNum] != INT16_MIN) ?
                (uint16_t) (65535 * pow(10, logVolume/20) + 0.5) : 0; /* log to linear with rounding */

        /* Update debug register */
        settingsRegMap[SETTINGS_REG_INFO_AUDIO9] = ((((uint32_t) speakerLinVolume[0]) << SETTINGS_REG_INFO_AUDIO9_PLAYVOL0_OFFS) & SETTINGS_REG_INFO_AUDIO9_PLAYVOL0_MASK) \
                                               | ((((uint32_t) speakerLinVolume[1]) << SETTINGS_REG_INFO_AUDIO9_PLAYVOL1_OFFS) & SETTINGS_REG_INFO_AUDIO9_PLAYVOL1_MASK);


        TU_LOG2("    Set Volume: %u.%u dB of channel: %u\r\n", speakerLogVolume[channelNum] / 256, speakerLogVolume[channelNum] % 256, channelNum);
      return true;

        // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
      return false;
    }
  }

  if ( entityID == AUDIO_CTRL_ID_MIC_CLOCK )
  {
    switch ( ctrlSel )
    {
      case AUDIO_CS_CTRL_SAM_FREQ:
        // channelNum is always zero in this case
        switch ( p_request->bRequest )
        {
          case AUDIO_CS_REQ_CUR:
            TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_4_t));
            uint32_t requested = ((audio_control_cur_4_t*) pBuff)->bCur;
            TU_VERIFY(valid_rate(requested));
            if (requested==microphoneSampleFreq && microphoneSampleFreqCfg) { settingsRegMap[EXP2_REG_RATE_SAME]++; return true; }
            settingsRegMap[EXP2_REG_RATE_CHANGE]++;
            bool restart = microphoneState != STATE_OFF;
            if (restart) reset_rx();
            microphoneSampleFreq = requested;
            TU_LOG2("    Set Mic. Sample Freq: %lu\r\n", microphoneSampleFreq);

            Timer_ADC_Init();
            if (restart) { tud_audio_clear_ep_in_ff(); start_rx(); }

            /* Update debug register */
            settingsRegMap[SETTINGS_REG_INFO_AUDIO2] = (((uint32_t) microphoneSampleFreqCfg) << SETTINGS_REG_INFO_AUDIO2_RECRATE_OFFS) & SETTINGS_REG_INFO_AUDIO2_RECRATE_MASK;

            return true;

          // Unknown/Unsupported control
          default:
            TU_BREAKPOINT();
            return false;
        }
      break;

      // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  if ( entityID == AUDIO_CTRL_ID_SPK_CLOCK )
  {
    switch ( ctrlSel )
    {
      case AUDIO_CS_CTRL_SAM_FREQ:
        // channelNum is always zero in this case
        switch ( p_request->bRequest )
        {
          case AUDIO_CS_REQ_CUR:
            TU_VERIFY(p_request->wLength == sizeof(audio_control_cur_4_t));
            uint32_t requested = ((audio_control_cur_4_t*) pBuff)->bCur;
            TU_VERIFY(valid_rate(requested));
            if (requested==speakerSampleFreq && speakerSampleFreqCfg) { settingsRegMap[EXP2_REG_RATE_SAME]++; return true; }
            settingsRegMap[EXP2_REG_RATE_CHANGE]++;
            bool restart = speakerState == STATE_RUN || speakerState == STATE_START;
            if (speakerState != STATE_OFF) { reset_tx(); settingsRegMap[EXP2_REG_TX_ABORT]++; }
            speakerSampleFreq = requested;
            TU_LOG2("    Set Spk. Sample Freq: %lu\r\n", speakerSampleFreq);

            Timer_DAC_Init();
            if (restart) { tud_audio_clear_ep_out_ff(); start_tx(); }

            /* Update debug register */
            settingsRegMap[SETTINGS_REG_INFO_AUDIO8] = (((uint32_t) speakerSampleFreqCfg) << SETTINGS_REG_INFO_AUDIO8_PLAYRATE_OFFS) & SETTINGS_REG_INFO_AUDIO8_PLAYRATE_MASK;

            return true;

          // Unknown/Unsupported control
          default:
            TU_BREAKPOINT();
            return false;
        }
      break;

      // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  return false;    // Yet not implemented
}

// Invoked when audio class specific get request received for an entity
bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const * p_request)
{
  (void) rhport;

  // Page 91 in UAC2 specification
  uint8_t channelNum = TU_U16_LOW(p_request->wValue);
  uint8_t ctrlSel = TU_U16_HIGH(p_request->wValue);
  uint8_t itf = TU_U16_LOW(p_request->wIndex);
  uint8_t entityID = TU_U16_HIGH(p_request->wIndex);

  TU_ASSERT(itf == ITF_NUM_AUDIO_CONTROL);

  // Input terminal (Microphone input)
  if (entityID == AUDIO_CTRL_ID_MIC_INPUT)
  {
    switch ( ctrlSel )
    {
      case AUDIO_TE_CTRL_CONNECTOR:
      {
        // The terminal connector control only has a get request with only the CUR attribute.
        audio_desc_channel_cluster_t ret;

        // Those are dummy values for now
        ret.bNrChannels = 1;
        ret.bmChannelConfig = 0;
        ret.iChannelNames = 0;

        TU_LOG2("    Get terminal connector\r\n");

        return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void*) &ret, sizeof(ret));
      }
      break;

        // Unknown/Unsupported control selector
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  // Output terminal (Speaker output)
  if (entityID == AUDIO_CTRL_ID_SPK_OUTPUT)
  {
    switch ( ctrlSel )
    {
      case AUDIO_TE_CTRL_CONNECTOR:
      {
        // The terminal connector control only has a get request with only the CUR attribute.
        audio_desc_channel_cluster_t ret;

        // Those are dummy values for now
        ret.bNrChannels = AUDIO_NUM_OUTCHANNELS;
        ret.bmChannelConfig = AIOC_STEREO_CHANNEL_CONFIG;
        ret.iChannelNames = 0;

        TU_LOG2("    Get terminal connector\r\n");

        return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void*) &ret, sizeof(ret));
      }
      break;

        // Unknown/Unsupported control selector
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  if (entityID == AUDIO_CTRL_ID_SPK_FUNIT)
  {
    TU_VERIFY(channelNum <= CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX);
      switch ( ctrlSel )
      {
        case AUDIO_FU_CTRL_MUTE:
          // Audio control mute cur parameter block consists of only one byte - we thus can send it right away
          // There does not exist a range parameter block for microphoneMute
          TU_LOG2("    Get Mute of channel: %u\r\n", channelNum);
          return tud_control_xfer(rhport, p_request, (void *)&speakerMute[channelNum], 1);

        case AUDIO_FU_CTRL_VOLUME:
          switch ( p_request->bRequest )
          {
            case AUDIO_CS_REQ_CUR:
              TU_LOG2("    Get Volume of channel: %u\r\n", channelNum);
              return tud_control_xfer(rhport, p_request, &speakerLogVolume[channelNum], sizeof(speakerLogVolume[channelNum]));

            case AUDIO_CS_REQ_RANGE:
              TU_LOG2("    Get Volume range of channel: %u\r\n", channelNum);

              /* The Volume Control is one of the building blocks of a Feature Unit. A Volume Control must support the
                CUR and RANGE(MIN, MAX, RES) attributes. The settings for the CUR, MIN, and MAX attributes can
                range from +127.9961 dB (0x7FFF) down to -127.9961 dB (0x8001) in steps of 1/256 dB or 0.00390625
                dB (0x0001). The settings for the RES attribute can only have positive values and range from 1/256 dB
                (0x0001) to +127.9961 dB (0x7FFF).
                In addition, code 0x8000, representing silence (i.e., -∞ dB), must always be implemented. However, it
                must never be reported as the MIN attribute value. */

              // Copy values - only for testing - better is version below
              audio_control_range_2_n_t(1) ret;

              /* From 1 (0dB) down to 1/65536 (-96dB) */
              ret.wNumSubRanges = 1;
              ret.subrange[0].bMin = -96 * 256;
              ret.subrange[0].bMax = 0;
              ret.subrange[0].bRes = 1;

              return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void*) &ret, sizeof(ret));

              // Unknown/Unsupported control
            default:
              TU_BREAKPOINT();
              return false;
          }
        break;

          // Unknown/Unsupported control
        default:
          TU_BREAKPOINT();
          return false;
      }
  }

  // Feature unit
  if (entityID == AUDIO_CTRL_ID_MIC_FUNIT)
  {
    TU_VERIFY(channelNum <= CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX);
    switch ( ctrlSel )
    {
      case AUDIO_FU_CTRL_MUTE:
        // Audio control microphoneMute cur parameter block consists of only one byte - we thus can send it right away
        // There does not exist a range parameter block for microphoneMute
        TU_LOG2("    Get Mute of channel: %u\r\n", channelNum);
        return tud_control_xfer(rhport, p_request, (void *)&microphoneMute[channelNum], 1);

      case AUDIO_FU_CTRL_VOLUME:
        switch ( p_request->bRequest )
        {
          case AUDIO_CS_REQ_CUR:
            TU_LOG2("    Get Volume of channel: %u\r\n", channelNum);
            return tud_control_xfer(rhport, p_request, &microphoneLogVolume[channelNum], sizeof(microphoneLogVolume[channelNum]));

          case AUDIO_CS_REQ_RANGE:
            TU_LOG2("    Get Volume range of channel: %u\r\n", channelNum);

            /* The Volume Control is one of the building blocks of a Feature Unit. A Volume Control must support the
              CUR and RANGE(MIN, MAX, RES) attributes. The settings for the CUR, MIN, and MAX attributes can
              range from +127.9961 dB (0x7FFF) down to -127.9961 dB (0x8001) in steps of 1/256 dB or 0.00390625
              dB (0x0001). The settings for the RES attribute can only have positive values and range from 1/256 dB
              (0x0001) to +127.9961 dB (0x7FFF).
              In addition, code 0x8000, representing silence (i.e., -∞ dB), must always be implemented. However, it
              must never be reported as the MIN attribute value. */

            // Copy values - only for testing - better is version below
            audio_control_range_2_n_t(1) ret;

            /* From 1 (0dB) down to 1/65536 (-96dB) */
            ret.wNumSubRanges = 1;
            ret.subrange[0].bMin = -96 * 256;
            ret.subrange[0].bMax = 0;
            ret.subrange[0].bRes = 1;

            return tud_audio_buffer_and_schedule_control_xfer(rhport, p_request, (void*) &ret, sizeof(ret));

            // Unknown/Unsupported control
          default:
            TU_BREAKPOINT();
            return false;
        }
      break;

        // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  // Clock Source unit
  if ( entityID == AUDIO_CTRL_ID_MIC_CLOCK )
  {
    switch ( ctrlSel )
    {
      case AUDIO_CS_CTRL_SAM_FREQ:
        // channelNum is always zero in this case
        switch ( p_request->bRequest )
        {
          case AUDIO_CS_REQ_CUR:
            TU_LOG2("    Get Mic. Sample Freq.\r\n");
            return tud_control_xfer(rhport, p_request, &microphoneSampleFreq, sizeof(microphoneSampleFreq));

          case AUDIO_CS_REQ_RANGE:
            TU_LOG2("    Get Mic. Sample Freq. range\r\n");
            return tud_control_xfer(rhport, p_request, &sampleFreqRng, sizeof(sampleFreqRng));

           // Unknown/Unsupported control
          default:
            TU_BREAKPOINT();
            return false;
        }
      break;

      case AUDIO_CS_CTRL_CLK_VALID:
        // Only cur attribute exists for this request
        TU_LOG2("    Get Mic Sample Freq. valid\r\n");

        uint8_t clkValid = 1;
        return tud_control_xfer(rhport, p_request, &clkValid, sizeof(clkValid));

      // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  // Clock Source unit
  if ( entityID == AUDIO_CTRL_ID_SPK_CLOCK )
  {
    switch ( ctrlSel )
    {
      case AUDIO_CS_CTRL_SAM_FREQ:
        // channelNum is always zero in this case
        switch ( p_request->bRequest )
        {
          case AUDIO_CS_REQ_CUR:
            TU_LOG2("    Get Spk. Sample Freq.\r\n");
            return tud_control_xfer(rhport, p_request, &speakerSampleFreq, sizeof(speakerSampleFreq));

          case AUDIO_CS_REQ_RANGE:
            TU_LOG2("    Get Spk. Sample Freq. range\r\n");
            return tud_control_xfer(rhport, p_request, &sampleFreqRng, sizeof(sampleFreqRng));

           // Unknown/Unsupported control
          default:
            TU_BREAKPOINT();
            return false;
        }
      break;

      case AUDIO_CS_CTRL_CLK_VALID:
        // Only cur attribute exists for this request
        TU_LOG2("    Get Spk. Sample Freq. valid\r\n");

        uint8_t clkValid = 1;
        return tud_control_xfer(rhport, p_request, &clkValid, sizeof(clkValid));

      // Unknown/Unsupported control
      default:
        TU_BREAKPOINT();
        return false;
    }
  }

  TU_LOG2("  Unsupported entity: %d\r\n", entityID);
  return false;     // Yet not implemented
}

bool tud_audio_tx_done_pre_load_cb(uint8_t rhport, uint8_t itf, uint8_t ep_in, uint8_t cur_alt_setting) {
    (void) rhport;
    (void) itf;
    (void) ep_in;
    (void) cur_alt_setting;

    if (microphoneState == STATE_START) {
        /* Start ADC sampling as soon as device stacks starts loading data (will be a ZLP for first frame) */
        uint8_t rxGainSetting = (settingsRegMap[SETTINGS_REG_AUDIO_RX] & SETTINGS_REG_AUDIO_RX_RXGAIN_MASK) >> SETTINGS_REG_AUDIO_RX_RXGAIN_OFFS;
        usb_audio_rxgain_t rxGain =
                (rxGainSetting == SETTINGS_REG_AUDIO_RX_RXGAIN_1X_ENUM) ? USB_AUDIO_RXGAIN_1X :
                (rxGainSetting == SETTINGS_REG_AUDIO_RX_RXGAIN_2X_ENUM) ? USB_AUDIO_RXGAIN_2X :
                (rxGainSetting == SETTINGS_REG_AUDIO_RX_RXGAIN_4X_ENUM) ? USB_AUDIO_RXGAIN_4X :
                (rxGainSetting == SETTINGS_REG_AUDIO_RX_RXGAIN_8X_ENUM) ? USB_AUDIO_RXGAIN_8X :
                (rxGainSetting == SETTINGS_REG_AUDIO_RX_RXGAIN_16X_ENUM) ? USB_AUDIO_RXGAIN_16X :
                USB_AUDIO_RXGAIN_1X;

        RX_Config(rxGain);

        NVIC_EnableIRQ(ADC1_2_IRQn);
        microphoneState = STATE_RUN;

        /* Update debug register */
        settingsRegMap[SETTINGS_REG_INFO_AUDIO0] = (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~SETTINGS_REG_INFO_AUDIO0_RECSTATE_MASK)
                                               | (((uint32_t) SETTINGS_REG_INFO_AUDIO0_RECSTATE_RUN_ENUM) << SETTINGS_REG_INFO_AUDIO0_RECSTATE_OFFS);
    }

    /* Match TinyUSB's full-speed UAC2 packet-size control, but use the
       application ring which is not cleared by SET_INTERFACE. The nominal
       size is based on the host-requested sample rate. */
    if (microphoneState == STATE_RUN && cur_alt_setting) {
        uint16_t normal=(microphoneSampleFreq/1000U)*2U;
        uint16_t small=normal-(microphoneSampleFreq%1000U ? 0U : 2U);
        uint16_t large=normal+2U, count=audio_ring_count(&rxFIFO), n=0;
        if (count>=small) {
            if (count<AIOC_RX_FIFO_BYTES/2U-2U && !rxBlackout) {
                n=small; rxBlackout=10;
            } else if (count>AIOC_RX_FIFO_BYTES/2U+2U && !rxBlackout) {
                n=large; rxBlackout=(microphoneSampleFreq%1000U ? 0U : 10U);
            } else {
                n=normal; if (rxBlackout) --rxBlackout;
            }
        }
        if (n>count) n=count&~1U;
        if (n) {
            n=audio_ring_read(&rxFIFO,rxPacket,n);
            uint16_t written=tud_audio_n_write(0,rxPacket,n);
            if (written<n) settingsRegMap[EXP2_REG_RX_DROP]+=(n-written)/2U;
        }
    }
    return true;
}

/* STM32 FSDEV writes the received payload into TinyUSB's FIFO in the USB
 * interrupt BEFORE this callback. Pull exactly this packet into the app ring
 * before TinyUSB rearms. This is the stock TinyUSB 0.17 FSDEV path. */
bool tud_audio_rx_done_pre_read_cb(uint8_t rhport, uint16_t n_bytes_received,
                                   uint8_t func_id, uint8_t ep_out, uint8_t alt)
{
    (void)rhport; (void)func_id; (void)ep_out;
    uint8_t discard[CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX];
    uint16_t accepted=0, read=0;
    uint16_t w=txFIFO.head;
    uint16_t free=AIOC_TX_FIFO_BYTES-audio_ring_count(&txFIFO);
    uint16_t offered=n_bytes_received&~3U;
    uint16_t wanted=(alt && (speakerState==STATE_START || speakerState==STATE_RUN)) ?
        (offered<free ? offered:free) : 0U;
    if (wanted) {
        uint16_t offset=w&(AIOC_TX_FIFO_BYTES-1U);
        uint16_t first=AIOC_TX_FIFO_BYTES-offset;
        if (first>wanted) first=wanted;
        uint16_t got=tud_audio_read(txFIFO.buffer+offset,first);
        read=got;
        if (got==first && wanted>first)
            read+=tud_audio_read(txFIFO.buffer,wanted-first);
        accepted=read&~3U;
        __atomic_signal_fence(__ATOMIC_RELEASE);
        txFIFO.head=w+accepted;
    }
    /* Always consume the rest of the completed USB packet, even when the
       application ring is full or the host submitted a malformed frame. */
    while (read<n_bytes_received) {
        uint16_t chunk=n_bytes_received-read;
        if (chunk>sizeof(discard)) chunk=sizeof(discard);
        uint16_t got=tud_audio_read(discard,chunk);
        if (!got) break;
        read+=got;
    }
    if (alt && (speakerState==STATE_START || speakerState==STATE_RUN)) {
        settingsRegMap[EXP2_REG_RX_PACKETS]++;
        settingsRegMap[EXP2_REG_RX_PACKET_FRAMES]+=offered/4U;
        settingsRegMap[EXP2_REG_TX_OVERFLOW]+=(n_bytes_received-accepted+3U)/4U;
    }
    return true;
}

bool tud_audio_rx_done_post_read_cb(uint8_t rhport, uint16_t n_bytes_received, uint8_t func_id, uint8_t ep_out, uint8_t cur_alt_setting)
{
    uint32_t gapNow=DWT->CYCCNT;
    if (lastPacketCycle && gapNow-lastPacketCycle>settingsRegMap[EXP2_REG_PACKET_GAP]) settingsRegMap[EXP2_REG_PACKET_GAP]=gapNow-lastPacketCycle;
    lastPacketCycle=gapNow;
    /* Get number of total bytes available in FIFO */
    uint16_t count = audio_ring_count(&txFIFO);

    /* Calculate min/max/average statistics of buffer fill level */
    uint16_t before = count > n_bytes_received ? count-n_bytes_received : 0;
    if (before < speakerBufferLvlMin) speakerBufferLvlMin = before;
    if (count >= AIOC_TX_FIFO_BYTES - CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX)
        settingsRegMap[EXP2_REG_TX_FIFO_FULL]++;
    if ( count > speakerBufferLvlMax) speakerBufferLvlMax = count;
    speakerBufferLvlAvg = ((uint64_t) speakerBufferLvlAvg * (65536 - SPEAKER_BUFFERLVL_AVG) + ((uint64_t) count << 16) * SPEAKER_BUFFERLVL_AVG) >> 16;

    if (speakerState == STATE_START) {
        if (count >= SPEAKER_BUFFERLVL_TARGET) {
            /* Wait until we are at buffer target fill level, then start DAC output */
            speakerState = STATE_RUN;
            TX_Config((settingsRegMap[SETTINGS_REG_AUDIO_TX] & SETTINGS_REG_AUDIO_TX_TXBOOST_MASK) ? USB_AUDIO_TXBOOST_ON : USB_AUDIO_TXBOOST_OFF);
            NVIC_EnableIRQ(TIM6_DAC1_IRQn);

            /* Update debug register */
            settingsRegMap[SETTINGS_REG_INFO_AUDIO0] = (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_MASK)
                                                   | (((uint32_t) SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_RUN_ENUM) << SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_OFFS);
        }

        /* Initialize/override min/max/avg during startup buffering */
        speakerBufferLvlAvg = (uint32_t) count << 16;
        speakerBufferLvlMin = count;
        speakerBufferLvlMax = count;
    }

    settingsRegMap[EXP2_REG_FIFO_MIN]=speakerBufferLvlMin;
    settingsRegMap[EXP2_REG_FIFO_MAX]=speakerBufferLvlMax;
    settingsRegMap[EXP2_REG_FIFO_AVG]=speakerBufferLvlAvg>>16;
    settingsRegMap[EXP2_REG_FIFO_POST]=count;
    /* Write to debug registers */
    settingsRegMap[SETTINGS_REG_INFO_AUDIO10] = ((uint32_t) (speakerBufferLvlAvg >> 16) << SETTINGS_REG_INFO_AUDIO10_PLAYBUFAVG_OFFS) & SETTINGS_REG_INFO_AUDIO10_PLAYBUFAVG_MASK;
    settingsRegMap[SETTINGS_REG_INFO_AUDIO11] = ((uint32_t) speakerBufferLvlMin         << SETTINGS_REG_INFO_AUDIO11_PLAYBUFMIN_OFFS) & SETTINGS_REG_INFO_AUDIO11_PLAYBUFMIN_MASK;
    settingsRegMap[SETTINGS_REG_INFO_AUDIO12] = ((uint32_t) speakerBufferLvlMax         << SETTINGS_REG_INFO_AUDIO12_PLAYBUFMAX_OFFS) & SETTINGS_REG_INFO_AUDIO12_PLAYBUFMAX_MASK;

    return true;
}


bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const * p_request)
{
    (void) rhport;
    (void) p_request;

    uint16_t itf = p_request->wIndex;
    uint16_t alt = p_request->wValue;

    switch(itf) {
    case ITF_NUM_AUDIO_STREAMING_IN:
        if (alt == 1) {
            /* Same-alt reselect preserves active stream. */
            if (microphoneState!=STATE_OFF) break;
            start_rx();

            /* Update debug register */
            settingsRegMap[SETTINGS_REG_INFO_AUDIO0] = (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~SETTINGS_REG_INFO_AUDIO0_RECSTATE_MASK)
                                                   | (((uint32_t) SETTINGS_REG_INFO_AUDIO0_RECSTATE_START_ENUM) << SETTINGS_REG_INFO_AUDIO0_RECSTATE_OFFS);
        }
        break;

    case ITF_NUM_AUDIO_STREAMING_OUT:
        if (alt == 1) {
            /* Speaker channel has been activated */
            if (speakerState==STATE_START || speakerState==STATE_RUN) {
                settingsRegMap[EXP2_REG_RESELECT]++; fbPrimed=false; feedbackPending=false; break;
            }
            if (speakerState==STATE_DRAIN) {
                settingsRegMap[EXP2_REG_TX_ABORT]++;
                settingsRegMap[EXP2_REG_DRAIN_INTERRUPTED]++;
            }
            settingsRegMap[EXP2_REG_TX_OPEN]++;
            start_tx();

            /* Update debug register */
            settingsRegMap[SETTINGS_REG_INFO_AUDIO0] = (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_MASK)
                                                   | (((uint32_t) SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_START_ENUM) << SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_OFFS);
        }
        break;

    default:
        TU_ASSERT(0, false);
        break;
    }

    return true;
}

bool tud_audio_set_itf_close_EP_cb(uint8_t rhport, tusb_control_request_t const *p_request) {
    (void) rhport;
    (void) p_request;

    uint16_t itf = p_request->wIndex;

    switch (itf) {
    case ITF_NUM_AUDIO_STREAMING_IN:
        /* Same-alt reselect does not stop capture. */
        if (p_request->wValue==1 || microphoneState==STATE_OFF) break;
        NVIC_DisableIRQ(ADC1_2_IRQn);
        settingsRegMap[EXP2_REG_RX_TERMINAL_DROP]+=rxDropRun;
        /* Samples still queued when the host disables capture were never delivered. */
        settingsRegMap[EXP2_REG_RX_CLOSE_QUEUED]+=audio_ring_count(&rxFIFO)/2U;
        reset_rx();

        /* Update debug register */
        settingsRegMap[SETTINGS_REG_INFO_AUDIO0] = (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~SETTINGS_REG_INFO_AUDIO0_RECSTATE_MASK)
                                               | (((uint32_t) SETTINGS_REG_INFO_AUDIO0_RECSTATE_OFF_ENUM) << SETTINGS_REG_INFO_AUDIO0_RECSTATE_OFFS);
        break;

    case ITF_NUM_AUDIO_STREAMING_OUT:
        /* Same-alt reselect keeps ring and DSP state. On alt0, USB no longer writes
           to the retained ring; drain in place, followed by lookahead and tail. */
        if (p_request->wValue==1) break;
        if (speakerState==STATE_DRAIN || speakerState==STATE_OFF) break;
        NVIC_DisableIRQ(TIM6_DAC1_IRQn);
        feedbackPending=false;
        if (speakerState==STATE_RUN || speakerState==STATE_START) {
            settingsRegMap[EXP2_REG_TX_CLOSE]++;
            settingsRegMap[EXP2_REG_TX_TERMINAL_GAP]+=txEmptyRun;
            closingCount=audio_ring_count(&txFIFO)/4U;
            closingIndex=0;
            /* RUN tracks the exact clock distance to the last accepted delayed
               frame. Do not flush an extra delay after a host-stop gap. */
            if (closingCount) drainRemaining=delayLine.length;
            if (closingCount || drainRemaining || txHold) {
                TX_Config((settingsRegMap[SETTINGS_REG_AUDIO_TX] & SETTINGS_REG_AUDIO_TX_TXBOOST_MASK) ? USB_AUDIO_TXBOOST_ON : USB_AUDIO_TXBOOST_OFF);
                speakerState=STATE_DRAIN;
                NVIC_EnableIRQ(TIM6_DAC1_IRQn);
            } else { reset_tx(); settingsRegMap[EXP2_REG_DRAIN_DONE]++; }
        }

        /* Update debug register */
        settingsRegMap[SETTINGS_REG_INFO_AUDIO0] = (settingsRegMap[SETTINGS_REG_INFO_AUDIO0] & ~SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_MASK)
                                               | (((uint32_t) SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_OFF_ENUM) << SETTINGS_REG_INFO_AUDIO0_PLAYSTATE_OFFS);
        break;

    default:
        TU_ASSERT(0, false);
        break;
    }

    return true;
}

void tud_audio_feedback_params_cb(uint8_t func_id, uint8_t alt_itf, audio_feedback_params_t* feedback_param)
{
    /* Configure parameters for feedback endpoint */
    feedback_param->frequency.mclk_freq = USB_SOF_TIMER_HZ;
    feedback_param->sample_freq = speakerSampleFreqCfg;
    feedback_param->method = AUDIO_FEEDBACK_METHOD_FREQUENCY_FIXED;
}

bool tud_audio_feedback_format_correction_cb(uint8_t func_id)
{
    /* Use the quirk detection to detect whether we need format correction (10.14) according to the USB specification (MacOS)
     * or whether we use no correction (16.16) as a quirk (Windows). Linux works either way. */
    if (tud_speed_get() == TUSB_SPEED_FULL) {
        return USB_DescUAC2Quirk() ? false : true;
    } else {
        return false;
    }
}

TU_ATTR_FAST_FUNC void tud_audio_feedback_interval_isr(uint8_t func_id, uint32_t frame_number, uint8_t interval_shift)
{
    if (speakerState!=STATE_START && speakerState!=STATE_RUN) return;
    uint32_t now=USB_SOF_TIMER_CNT;
    uint32_t cycles=now-fbPrevCycle; fbPrevCycle=now;
    uint32_t interval=1U << (interval_shift<8?interval_shift:0);
    uint32_t expected=(USB_SOF_TIMER_HZ/1000U)*interval;
    uint32_t nominal=(uint32_t)(((uint64_t)speakerSampleFreqCfg<<16)/1000U);
    if (!fbPrimed) { fbBase=nominal; fbPrimed=true; }
    else if (cycles>expected*9U/10U && cycles<expected*11U/10U) {
        uint32_t raw=(uint32_t)((((uint64_t)cycles*speakerSampleFreqCfg)<<16)/((uint64_t)USB_SOF_TIMER_HZ*interval));
        fbBase=(uint32_t)((int32_t)fbBase+((int32_t)raw-(int32_t)fbBase)/8);
    }
    uint32_t feedback=fbBase;

    /* Couple the buffer level bias to the feedback value to avoid buffer drift */
    if (speakerState == STATE_RUN) {
        int32_t bias = (int32_t) speakerBufferLvlAvg - ((int32_t) SPEAKER_BUFFERLVL_TARGET << 16); /* 16.16 format same as feedback */
        int32_t correction=bias/SPEAKER_BUFLVL_FB_DIV;
        /* More headroom, with bounded emergency response near ring edges. */
        int32_t limit=24576;
        if ((speakerBufferLvlAvg>>16)>AIOC_TX_FIFO_BYTES*3U/4U ||
            (speakerBufferLvlAvg>>16)<SPEAKER_BUFFERLVL_TARGET/3U) { correction*=2; limit=49152; }
        if (correction>limit) correction=limit;
        if (correction< -limit) correction= -limit;
        feedback=(uint32_t)((int32_t)feedback-correction);
    }

    /* The size of isochronous packets created by the device must be within the limits specified in FMT-2.0 section 2.3.1.1.
     * This means that the deviation of actual packet size from nominal size must not exceed +/- one audio slot
     * (audio slot = channel count samples). */
    uint32_t sampleFreq = speakerSampleFreq;
    uint32_t min_value = (sampleFreq/1000 - 1) << 16; /* 1000 for full-speed USB */
    uint32_t max_value = (sampleFreq/1000 + 1) << 16;

    /* Limit */
    if ( feedback > max_value ) feedback = max_value;
    if ( feedback < min_value ) feedback = min_value;

    /* SOF timestamp calculation stays in ISR; endpoint claim/xfer does not. */
    (void)func_id;
    pendingFeedback=feedback; feedbackPending=true;

    /* Handle min/max/avg statistics */
    if (feedback < speakerFeedbackMin) speakerFeedbackMin = feedback;
    if (feedback > speakerFeedbackMax) speakerFeedbackMax = feedback;
    speakerFeedbackAvg = (speakerFeedbackAvg * (65536 - SPEAKER_FEEDBACK_AVG) + ((uint64_t) feedback << 16) * SPEAKER_FEEDBACK_AVG) >> 16;

    if (speakerState == STATE_START) {
        /* Initialize/overwrite min/max/avg during start */
        speakerFeedbackAvg = (uint64_t) feedback << 16;
        speakerFeedbackMin = feedback;
        speakerFeedbackMax = feedback;
    }

    /* Write to debug registers */
    settingsRegMap[SETTINGS_REG_INFO_AUDIO13] = ((uint32_t) (speakerFeedbackAvg >> 16) << SETTINGS_REG_INFO_AUDIO13_PLAYFBAVG_OFFS) & SETTINGS_REG_INFO_AUDIO13_PLAYFBAVG_MASK;
    settingsRegMap[SETTINGS_REG_INFO_AUDIO14] = ((uint32_t) speakerFeedbackMin         << SETTINGS_REG_INFO_AUDIO14_PLAYFBMIN_OFFS) & SETTINGS_REG_INFO_AUDIO14_PLAYFBMIN_MASK;
    settingsRegMap[SETTINGS_REG_INFO_AUDIO15] = ((uint32_t) speakerFeedbackMax         << SETTINGS_REG_INFO_AUDIO15_PLAYFBMAX_OFFS) & SETTINGS_REG_INFO_AUDIO15_PLAYFBMAX_MASK;
}

void USB_AudioTask(void) {
    uint32_t irq=__get_PRIMASK(); __disable_irq();
    bool pending=feedbackPending;
    uint32_t value=pendingFeedback;
    feedbackPending=false;
    __set_PRIMASK(irq);
    if (pending && tud_ready() && (speakerState==STATE_RUN || speakerState==STATE_START)) {
        if (tud_audio_n_fb_set(0,value)) {
            settingsRegMap[EXP2_REG_FB_UPDATES]++;
            settingsRegMap[EXP2_REG_FB_LAST]=value;
        }
    }
}

static inline void ADC_body(void)
{
    if ((ADC1->ISR & ADC_ISR_EOS) || (ADC2->ISR & ADC_ISR_EOS)) {
        int16_t sample=0;
        if (ADC1->ISR & ADC_ISR_EOS) { ADC1->ISR=ADC_ISR_EOS; sample=(int16_t)((int32_t)ADC1->DR-32768); }
        if (ADC2->ISR & ADC_ISR_EOS) { ADC2->ISR=ADC_ISR_EOS; sample=(int16_t)((int32_t)ADC2->DR-32768); }
        bool muted=microphoneMute[0] || microphoneMute[1];
        int32_t threshold=settingsRegMap[SETTINGS_REG_VCOS_LVLCTRL]&0xffff;
        if (!muted && (sample>threshold || sample < -threshold)) {
            rxHold=rxHoldReload; set_vcos(true);
        } else if (rxHold && !--rxHold) set_vcos(false);
        sample=muted?0:PCMScale(PCMScale(sample,microphoneLinVolume[1]),microphoneLinVolume[0]);
        if (!audio_fifo_write_sample(&rxFIFO,sample)) { settingsRegMap[EXP2_REG_RX_DROP]++; rxDropRun++; }
        else if (rxDropRun) {
            settingsRegMap[EXP2_REG_RX_RECOVERED_DROP]+=rxDropRun;
            rxDropRun=0;
        }
    }
}
static inline void DAC_body(void)
{
    if (!(TIM6->SR & TIM_SR_UIF)) return;
    TIM6->SR=(uint32_t)~TIM_SR_UIF;
    int16_t sample=0;
    bool blocked=IO_VPTTBlocked();
    if (speakerState==STATE_RUN || (speakerState==STATE_DRAIN && closingIndex<closingCount)) {
        int16_t frame[2]={0,0};
        bool accepted=true;
        if (speakerState==STATE_DRAIN) {
            if (!audio_fifo_read_frame(&txFIFO,frame)) { frame[0]=frame[1]=0; settingsRegMap[EXP2_REG_TX_ABORT]++; closingIndex=closingCount; accepted=false; }
            else closingIndex++;
        } else if (!audio_fifo_read_frame(&txFIFO,frame)) {
            frame[0]=frame[1]=0; accepted=false; settingsRegMap[EXP2_REG_TX_UNDERRUN]++; txEmptyRun++;
            if (!underrunActive) settingsRegMap[EXP2_REG_UNDERRUN_EVENTS]++;
            underrunActive=true;
        } else if (underrunActive) {
            settingsRegMap[EXP2_REG_TX_RECOVERED_GAP]+=txEmptyRun;
            underrunActive=false; txEmptyRun=0;
        }
        int16_t l=(!speakerMute[0]&&!speakerMute[1])?frame[0]:0;
        int16_t r=(!speakerMute[0]&&!speakerMute[2])?frame[1]:0;
        int16_t raw=PCMMix(l,r,txMixMode);
        int32_t threshold=settingsRegMap[SETTINGS_REG_VPTT_LVLCTRL]&0xffff;
        sample=PCMScale(PCMMix(PCMScale(l,speakerLinVolume[1]),PCMScale(r,speakerLinVolume[2]),txMixMode),speakerLinVolume[0]);
        /* Trigger before the delayed output. Continue tracking incoming energy
           through timeout lockout so an ongoing signal cannot re-key it. */
        if (raw>threshold || raw < -threshold) {
            txHold=txHoldReload; if (!txActive) set_vptt(true);
        } else if (txHold && !--txHold) set_vptt(false);
        if (blocked || speakerMute[0]) {
            TXDelay_Reset(&delayLine,delayLine.length);
            drainRemaining=0;
            sample=0;
        } else {
            sample=TXDelay_Push(&delayLine,sample);
            if (accepted) drainRemaining=delayLine.length;
            else if (drainRemaining) drainRemaining--;
        }
    } else if (speakerState==STATE_DRAIN) {
        if (drainRemaining) { sample=TXDelay_Push(&delayLine,0); drainRemaining--; }
        if (txHold && !--txHold) set_vptt(false);
        if (blocked || speakerMute[0]) {
            TXDelay_Reset(&delayLine,delayLine.length); drainRemaining=0; sample=0;
        }
        if (!drainRemaining && !txHold) {
            NVIC_DisableIRQ(TIM6_DAC1_IRQn);
            speakerState=STATE_OFF; set_vptt(false);
            settingsRegMap[EXP2_REG_DRAIN_DONE]++;
            settingsRegMap[EXP2_REG_FIFO_POST]=0;
        }
    } else {
        NVIC_DisableIRQ(TIM6_DAC1_IRQn);
        set_vptt(false);
    }
    if (!SETTINGS_GET(SETTINGS_REG_FOXHUNT_CTRL, INTERVAL))
        DAC1->DHR12L1=(uint16_t)((int32_t)sample+32768);
}

void ADC1_2_IRQHandler(void) {
    uint32_t start=DWT->CYCCNT;
    ADC_body();
    uint32_t elapsed=DWT->CYCCNT-start;
    adcCycles+=elapsed;
    if (elapsed>settingsRegMap[EXP2_REG_ADC_PEAK]) settingsRegMap[EXP2_REG_ADC_PEAK]=elapsed;
}
void TIM6_DAC_IRQHandler(void) {
    uint32_t start=DWT->CYCCNT;
    DAC_body();
    uint32_t elapsed=DWT->CYCCNT-start;
    dacCycles+=elapsed;
    if (elapsed>settingsRegMap[EXP2_REG_DAC_PEAK]) settingsRegMap[EXP2_REG_DAC_PEAK]=elapsed;
}
void USB_AudioDiagnosticsTick(void) {
    static uint32_t last;
    uint32_t irq=__get_PRIMASK(); __disable_irq();
    uint32_t now=DWT->CYCCNT, elapsed=now-last, a=adcCycles, d=dacCycles;
    adcCycles=dacCycles=0; last=now;
    __set_PRIMASK(irq);
    if (elapsed) settingsRegMap[EXP2_REG_ISR_LOAD]=(uint32_t)(((uint64_t)a+d)*1000U/elapsed);
}
static void GPIO_Init(void)
{
    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOB_CLK_ENABLE();

    GPIO_InitTypeDef ADCInGpio;
    ADCInGpio.Pin = GPIO_PIN_2;
    ADCInGpio.Mode = GPIO_MODE_ANALOG;
    ADCInGpio.Pull = GPIO_NOPULL;
    ADCInGpio.Speed = GPIO_SPEED_FREQ_LOW;
    ADCInGpio.Alternate = 0;
    HAL_GPIO_Init(GPIOB, &ADCInGpio);

    GPIO_InitTypeDef OPAMP1InGpio;
    OPAMP1InGpio.Pin = GPIO_PIN_5;
    OPAMP1InGpio.Mode = GPIO_MODE_ANALOG;
    OPAMP1InGpio.Pull = GPIO_NOPULL;
    OPAMP1InGpio.Speed = GPIO_SPEED_FREQ_LOW;
    OPAMP1InGpio.Alternate = 0;
    HAL_GPIO_Init(GPIOA, &OPAMP1InGpio);

    GPIO_InitTypeDef OPAMP2OutGpio;
    OPAMP2OutGpio.Pin = GPIO_PIN_6;
    OPAMP2OutGpio.Mode = GPIO_MODE_ANALOG;
    OPAMP2OutGpio.Pull = GPIO_NOPULL;
    OPAMP2OutGpio.Speed = GPIO_SPEED_FREQ_LOW;
    OPAMP2OutGpio.Alternate = 0;
    HAL_GPIO_Init(GPIOA, &OPAMP2OutGpio);

    GPIO_InitTypeDef SamplerateGpio;
    SamplerateGpio.Pin = GPIO_PIN_0;
    SamplerateGpio.Mode = GPIO_MODE_AF_PP;
    SamplerateGpio.Pull = GPIO_NOPULL;
    SamplerateGpio.Speed = GPIO_SPEED_FREQ_HIGH;
    SamplerateGpio.Alternate = GPIO_AF2_TIM3;
    HAL_GPIO_Init(GPIOB, &SamplerateGpio);

    GPIO_InitTypeDef DACOutGpio;
    DACOutGpio.Pin = GPIO_PIN_4;
    DACOutGpio.Mode = GPIO_MODE_ANALOG;
    DACOutGpio.Pull = GPIO_NOPULL;
    DACOutGpio.Speed = GPIO_SPEED_FREQ_LOW;
    DACOutGpio.Alternate = 0;
    HAL_GPIO_Init(GPIOA, &DACOutGpio);

    GPIO_InitTypeDef DACAttenGpio;
    DACAttenGpio.Pin = GPIO_PIN_3;
    DACAttenGpio.Mode = GPIO_MODE_OUTPUT_OD;
    DACAttenGpio.Pull = GPIO_NOPULL;
    DACAttenGpio.Speed = GPIO_SPEED_FREQ_LOW;
    DACAttenGpio.Alternate = 0;
    HAL_GPIO_Init(GPIOA, &DACAttenGpio);
}

static void Timer_ADC_Init(void)
{
	/* Calculate clock rate divider for requested sample rate with rounding */
	uint32_t timerFreq = (HAL_RCC_GetHCLKFreq() == HAL_RCC_GetPCLK1Freq()) ? HAL_RCC_GetPCLK1Freq() : 2 * HAL_RCC_GetPCLK1Freq();
	uint32_t rateDivider = (timerFreq + microphoneSampleFreq / 2) / microphoneSampleFreq;

	/* Store actually realized samplerate */
	microphoneSampleFreqCfg = timerFreq / rateDivider;

	/* Enable clock and (re-) initialize timer */
    __HAL_RCC_TIM3_CLK_ENABLE();

    /* TIM3_TRGO triggers ADC2 */
    TIM3->CR1 &= ~TIM_CR1_CEN;
    TIM3->CR1 = TIM_CLOCKDIVISION_DIV1 | TIM_COUNTERMODE_UP | TIM_AUTORELOAD_PRELOAD_ENABLE;
    TIM3->CR2 = TIM_TRGO_UPDATE;
    TIM3->PSC = 0;
    TIM3->ARR = rateDivider - 1;
    TIM3->EGR = TIM_EGR_UG;
#if 1 /* Output sample rate on compare channel 3 */
    TIM3->CCMR2 =  TIM_OCMODE_PWM1 | TIM_CCMR2_OC3PE;
    TIM3->CCER = (0 << TIM_CCER_CC3P_Pos) | TIM_CCER_CC3E;
    TIM3->CCR3 = rateDivider/2 - 1;
#endif
    TIM3->CR1 |= TIM_CR1_CEN;
}

static void Timer_DAC_Init(void)
{
    /* Calculate clock rate divider for requested sample rate with rounding */
    uint32_t timerFreq = (HAL_RCC_GetHCLKFreq() == HAL_RCC_GetPCLK1Freq()) ? HAL_RCC_GetPCLK1Freq() : 2 * HAL_RCC_GetPCLK1Freq();
    uint32_t rateDivider = (timerFreq + speakerSampleFreq / 2) / speakerSampleFreq;

    /* Store actually realized samplerate for feedback algorithm to use */
    speakerSampleFreqCfg = timerFreq / rateDivider;

    /* Enable clock and (re-) initialize timer */
    __HAL_RCC_TIM6_CLK_ENABLE();

    /* TIM6_TRGO triggers DAC */
    TIM6->CR1 &= ~TIM_CR1_CEN;
    TIM6->CR1 = TIM_CLOCKDIVISION_DIV1 | TIM_COUNTERMODE_UP | TIM_AUTORELOAD_PRELOAD_ENABLE;
    TIM6->CR2 = TIM_TRGO_UPDATE;
    TIM6->PSC = 0;
    TIM6->ARR = rateDivider - 1;
    TIM6->EGR = TIM_EGR_UG;

    TIM6->DIER = TIM_DIER_UIE;
    TIM6->CR1 |= TIM_CR1_CEN;

    NVIC_SetPriority(TIM6_DAC1_IRQn, AIOC_IRQ_PRIO_AUDIO);
}

static void ADC_Init(void)
{
    /* We use two ADCs. ADC1 is used, when OPAMP(PGA) is used. Otherwise ADC2 with direct hardware connection is used */
    __HAL_RCC_ADC1_CLK_ENABLE();
    __HAL_RCC_ADC2_CLK_ENABLE();

    ADC1->CR = 0x00 << ADC_CR_ADVREGEN_Pos;
    ADC2->CR = 0x00 << ADC_CR_ADVREGEN_Pos;
    ADC1->CR = 0x01 << ADC_CR_ADVREGEN_Pos;
    ADC2->CR = 0x01 << ADC_CR_ADVREGEN_Pos;

    for (uint32_t i=0; i<200; i++) {
        asm volatile ("nop");
    }

    /* Select AHB clock */
    ADC12_COMMON->CCR = (0x1 << ADC12_CCR_CKMODE_Pos) | (0x00 << ADC12_CCR_MULTI_Pos);

    ADC1->CR |= ADC_CR_ADCAL;
    ADC2->CR |= ADC_CR_ADCAL;

    while ( (ADC1->CR & ADC_CR_ADCAL) || (ADC2->CR & ADC_CR_ADCAL) )
        ;

    ADC1->CR |= ADC_CR_ADEN;
    ADC2->CR |= ADC_CR_ADEN;

    /* Wait for ADC to be ready */
    while (!(ADC1->ISR & ADC_ISR_ADRDY) || !(ADC2->ISR & ADC_ISR_ADRDY) )
        ;

    /* External Trigger on TIM3_TRGO, left aligned data with 12 bit resolution */
    ADC1->CFGR = (0x01 << ADC_CFGR_EXTEN_Pos)  | (0x04 << ADC_CFGR_EXTSEL_Pos) | (ADC_CFGR_ALIGN) | (0x00 << ADC_CFGR_RES_Pos);
    ADC2->CFGR = (0x01 << ADC_CFGR_EXTEN_Pos)  | (0x04 << ADC_CFGR_EXTSEL_Pos) | (ADC_CFGR_ALIGN) | (0x00 << ADC_CFGR_RES_Pos);

    /* Maximum sample time of 601.5 cycles for channel 3/channel 12. */
    ADC1->SMPR1 = 0x7 << ADC_SMPR1_SMP3_Pos;
    ADC2->SMPR2 = 0x7 << ADC_SMPR2_SMP12_Pos;

    /* Sample only channel 3/channel 12 in a regular sequence */
    ADC1->SQR1 = ( 3 << ADC_SQR1_SQ1_Pos) | (0 << ADC_SQR1_L_Pos);
    ADC2->SQR1 = (12 << ADC_SQR1_SQ1_Pos) | (0 << ADC_SQR1_L_Pos);

    /* Enable Interrupt Request */
    ADC1->IER = ADC_IER_EOSIE;
    ADC2->IER = ADC_IER_EOSIE;

    NVIC_SetPriority(ADC1_2_IRQn, AIOC_IRQ_PRIO_AUDIO);
}

static void DAC_Init(void)
{
    __HAL_RCC_DAC1_CLK_ENABLE();

    /* Select TIM6 TRGO as trigger and enable DAC */
    DAC->CR = (0x0 << DAC_CR_TSEL1_Pos) | DAC_CR_TEN1 | DAC_CR_EN1;

    /* Output VDD/2 */
    DAC1->DHR12L1 = 32768;
}

static void RX_Config(usb_audio_rxgain_t rxGain)
{
    /* Disable OPAMPs */
    OPAMP1->CSR = 0x00;
    OPAMP2->CSR = 0x00;

    if (rxGain == USB_AUDIO_RXGAIN_1X) {
        /* Legacy mode that is compatible with pre-v1.2 hardware */
        OPAMP2->CSR = OPAMP_FOLLOWER_MODE | OPAMP_VREF_50VDDA | OPAMP_CSR_FORCEVP | OPAMP2_CSR_OPAMP2EN; /* 50% VDD for bias */

        /* Start ADC2 with direct hardware ADC input (no PGA in between) */
        if (ADC1->CR & ADC_CR_ADSTART)      ADC1->CR |= ADC_CR_ADSTP;
        if (!(ADC2->CR & ADC_CR_ADSTART))   ADC2->CR |= ADC_CR_ADSTART;
    } else {
        /* Initialize OPAMPs so that OPAMP1 is a PGA (non inverting) and OPAMP2 produces the correct DC-bias voltage according to OPAMP1 gain. */
        static const uint32_t pgaConfig[] = {
            [USB_AUDIO_RXGAIN_2X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_2,          /* ADCin: 0.825V +/- 0.825V */
            [USB_AUDIO_RXGAIN_4X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_4,          /* ADCin: 0.4125V +/- 0.4125V */
            [USB_AUDIO_RXGAIN_8X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_8,          /* ADCin: 0.20625V +/- 0.20625V */
            [USB_AUDIO_RXGAIN_16X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_16         /* ADCin: 0.103125V +/- 0.103125V */
        };

        static const uint32_t biasConfig[] = {
            [USB_AUDIO_RXGAIN_2X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_8,          /* 3.3V * 3.3% * 8 = 0.8712V */
            [USB_AUDIO_RXGAIN_4X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_4,          /* 3.3V * 3.3% * 4 = 0.4356V */
            [USB_AUDIO_RXGAIN_8X] = OPAMP_PGA_MODE | OPAMP_PGA_GAIN_2,          /* 3.3V * 3.3% * 2 = 0.2178V */
            [USB_AUDIO_RXGAIN_16X] = OPAMP_FOLLOWER_MODE                        /* 3.3V * 3.3% * 1 = 0.1089V */
        };

        /* Set up OPAMP1 PGA */
        OPAMP1->CSR = pgaConfig[rxGain] | OPAMP_NONINVERTINGINPUT_IO3 | OPAMP1_CSR_OPAMP1EN;

        /* Add a trimming offset adjustment to get closer to the required bias voltage reference of 1.65V/16 = 103mV.
         * Default setting is 3.3V * 3.3% = 109mV.
         * These return the factory trim values, because the CSR register (and thus the USERTRIM bit) is 0 */
        uint32_t trimmingOffsetP2 = (OPAMP2->CSR & OPAMP2_CSR_TRIMOFFSETP_Msk) >> OPAMP2_CSR_TRIMOFFSETP_Pos;
        uint32_t trimmingOffsetN2 = (OPAMP2->CSR & OPAMP2_CSR_TRIMOFFSETN_Msk) >> OPAMP2_CSR_TRIMOFFSETN_Pos;
        int8_t trimAdjust = 7; /* Found empirically. It looks like 1 step amounts to roughly 1mV input offset */

        /* Observe the register limits, do saturated arithmetic */
        trimmingOffsetP2 = (((int32_t) trimmingOffsetP2 + trimAdjust) <= 0x1F) ? trimmingOffsetP2 + trimAdjust : 0x1F;
        trimmingOffsetN2 = (((int32_t) trimmingOffsetN2 - trimAdjust) >= 0x00) ? trimmingOffsetN2 - trimAdjust : 0x00;

        /* Set up OPAMP2 bias voltage generation, disable the factory trimming */
        OPAMP2->CSR = biasConfig[rxGain] | OPAMP_VREF_3VDDA | OPAMP_CSR_FORCEVP | OPAMP2_CSR_OPAMP2EN | OPAMP_TRIMMING_USER;

        /* Load trimming values */
        OPAMP2->CSR |= (OPAMP2->CSR & ~(OPAMP2_CSR_TRIMOFFSETP_Msk | OPAMP2_CSR_TRIMOFFSETN_Msk)) |
                ((trimmingOffsetP2 << OPAMP2_CSR_TRIMOFFSETP_Pos) & OPAMP2_CSR_TRIMOFFSETP_Msk) |
                ((trimmingOffsetN2 << OPAMP2_CSR_TRIMOFFSETN_Pos) & OPAMP2_CSR_TRIMOFFSETN_Msk);

        /* Start ADC1 using PGA output as ADC input */
        if (ADC2->CR & ADC_CR_ADSTART)      ADC2->CR |= ADC_CR_ADSTP;
        if (!(ADC1->CR & ADC_CR_ADSTART))   ADC1->CR |= ADC_CR_ADSTART;
    }
}

static void TX_Config(usb_audio_txboost_t txBoost)
{
    /* Set PINA3 (ATTEN Hi-Z) in TX Boost mode, reset PINA3 (pull ATTEN low) in normal mode */
    if (txBoost == USB_AUDIO_TXBOOST_ON) {
        GPIOA->BSRR = GPIO_BSRR_BS_3;
    } else {
        GPIOA->BRR = GPIO_BRR_BR_3;
    }
}

void USB_AudioInit(void)
{
    GPIO_Init();
    Timer_ADC_Init();
    Timer_DAC_Init();
    ADC_Init();
    DAC_Init();

    /* Report actual compiled FIFO capacity even before the first stream. */
    settingsRegMap[EXP2_REG_FIFO_CAPACITY]=AIOC_TX_FIFO_BYTES;
    settingsRegMap[EXP2_REG_FIFO_TARGET]=SPEAKER_BUFFERLVL_TARGET;

    /* VPTT and VCOS hang times now use sample-clock counters. */
}

void USB_AudioGetSpeakerFeedbackStats(usb_audio_fbstats_t * status)
{
    *status = (usb_audio_fbstats_t) {
        .feedbackMin = speakerFeedbackMin,
        .feedbackMax = speakerFeedbackMax,
        .feedbackAvg = (uint32_t) (speakerFeedbackAvg >> 16)
    };
}

void USB_AudioGetSpeakerBufferStats(usb_audio_bufstats_t * status)
{
    *status = (usb_audio_bufstats_t) {
        .bufLevelMin = speakerBufferLvlMin,
        .bufLevelMax =  speakerBufferLvlMax,
        .bufLevelAvg = (uint16_t) (speakerBufferLvlAvg >> 16)
    };

}
