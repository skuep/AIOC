# AIOC Exp2 Beta2 — stereo USB TX and VPTT lookahead

## Motivation

Two issues motivated this experimental firmware for the All-In-One Cable (AIOC), based on upstream v1.4.1:

- **VPTT start-up delay:** VPTT can assert before the radio has finished switching to transmit which clipped the first tones. This is especially noticeable in SSTV using [SSTV Encoder](https://play.google.com/store/apps/details?id=om.sstvencoder). Missing synchronization tones resulted in unreceived images on RX stations in all tests. Manual workaround is holding down the PTT before trying to transmit the SSTV audio. But that is cumbersome.
- **Android mono USB playback:** on a Redmi Note 13 Pro+ 5G (23090RA98G), Android 16 / HyperOS OS3.0.304.0.WNOEUXM, the original AIOC's mono USB output failed with SSTV Encoder. Playback was routed to the phone speaker rather than the AIOC. TX using AIOC just wouldn't work. 

The inspection showed the following relevant errors:

```text
AudioALSAStreamOut: dynamic USB channels 1 mask 0x1.
F AudioFlinger_Threads: HAL channel mask 0x1 not supported for mixed output
F libc: Fatal signal 6 (SIGABRT)
```

This points to a mono HAL channel incompatibility on TX. It does indeed loke like some Android systems have a beef with external USB mono soundcards. Advertising two USB playback channels resolved the routing problem in development testing. 

## Changes

- Stereo USB playback (TX) with select mono downmix, left or right channel. USB capture (RX) remains mono.
- Configurable VPTT audio lookahead (0–200 ms, default 0 ms), allowing the radio to key up before delayed audio reaches it.
- Improved audio buffering, clock feedback, stream reopen/drain handling, PTT arbitration and USB lifecycle handling.
- Adjustable VPTT threshold and tail, optional TX timeout (1–3600 s, 0 disables it).
- Optimized audio processing and UART buffering, retaining serial programming, HID/CM108, VCOS and DFU support.
- Read-only diagnostics for audio losses, FIFO occupancy, UART, PTT, USB lifecycle, stack usage and approximate audio ISR load.

### What's new in Beta2

**Back to unmodified TinyUSB.** 

Chip sadly uses only 512B on USB PMA. Beta2 uses somewhat more memory than Beta1 because we cannot optimise TinyUSB packages. One option would be to make smaller CDC max packets (16B instead of 32B) but that could somewhat hinder the capabilities of UART radio programming. 
The other option is to remain CDC bulk packets at 32 bytes. That means reducing HID interrupt IN packet from 8 to 4 bytes which frees the remaining PMA space. It doesn't look like we sacrifice anything important because of that.

## Resource comparison

| Feature / resource | Official v1.4.1 | Exp2 Beta1 | Exp2 Beta2 |
|---|---:|---:|---:|
| USB TX / RX channels | 1 / 1 | 2 / 1 | 2 / 1 |
| Audio FIFO TX / RX | 1 / 1 KiB | 2 / 1 KiB | 2 / 1 KiB |
| VPTT lookahead | — | 0–200 ms | 0–200 ms |
| CDC bulk max packet | 64 B | 32 B | 32 B |
| HID interrupt IN max packet | 8 B | 8 B | 4 B |
| Flash image span, excluding settings sector | 55,512 B | 61,288 B | 57,588 B |
| Static SRAM, including alignment | 6,036 B | 27,364 B | 28,180 B |
| Linker SRAM budget | 16 KiB | 32 KiB | 32 KiB |
| SRAM above static allocation (includes stack) | 10,348 B | 5,404 B | 4,588 B |
| Minimum reserved stack | 256 B | 2,048 B | 2,048 B |
| USB PMA | Not measured | 508/512 B | 512/512 B |
| TinyUSB modifications | No | Yes | No |

Beta2 has additional USB staging buffers (512 B TX / 128 B RX). Its static PMA budget is fully allocated, so additional endpoint memory cannot be added without redesign.

## Hardware validation

AIOC HW 1.0 (STM32F302CB target), Windows WASAPI and Raspberry Pi 5 Linux ALSA, 48 kHz. Stress tests used 900 s full duplex, 50 stream reopen cycles and 100 VPTT pulses.

| Firmware / test | PASS | WARN | FAIL | SKIP |
|---|---:|---:|---:|---:|
| Official v1.4.1 — Windows | 30 | 0 | 1 | 5 |
| Official v1.4.1 — Linux | 31 | 0 | 0 | 5 |
| Beta2 — Windows | 72 | 0 | 1 | 4 |
| Beta2 — Linux, direct USB connection | 66 | 7 | 0 | 4 |

Official comparison used stress tester v1.2 with a 300 s full-duplex phase, 20 reopen cycles and 50 VPTT pulses and Beta2 used v1.6. 

- No in-stream TX underruns or RX drops in either Windows run or the direct-USB Linux run. Some Linux warnings occurred in trailing runs at stream close so no analog impact on the audio. Probably the way ALSA driver is designed. So far so good.
- Across Beta2 runs: sampled TX FIFO peak 1,172/2,048 B (57.2%), highest observed stack usage 1,036/4,588 B. Median full-duplex audio ISR load was approximately 43.4% on Windows and 41.1% on Linux.
- No new USB bus resets or PMA flags observed at IRQ entry during the tests. 
- BF-888S programming and SSTV transmission were successfully tested with Beta2. 

## Known limitations

- Windows combined DTR/RTS state mismatch was also reproduced with the official firmware and remains unresolved.
- Stock TinyUSB does not expose the former custom PMA allocator / raw CDC SETUP diagnostics. The stress tester reports these as unavailable. IRQ-entry PMA observations cannot detect every possible internal overrun.
- At abrupt stream close, packets not yet delivered to the AIOC application ring may be lost.
- CDC zero-length packet and deferred reset handling use existing TinyUSB internal interfaces.
- Wider hardware/Android coverage, UART loopback and Beta2 suspend/reconnect and DFU rollback still need verification.

## Configuration and testing

Save settings and keep a known-good recovery image. Enter DFU using the normal AIOC workflow and flash the BIN at `0x08000000`. Close audio applications and disconnect the radio before automated stress testing.

Example SSTV configuration (reopen playback after changing settings):

```sh
python -m pip install hidapi numpy sounddevice pyserial
python aioc-exp2-config-beta2.py --vptt-ptt1 --prekey-ms 200 --tail-ms 150 --store
python aioc-stress-test-v1.6.py --radio-disconnected --duration 900 --cycles 50 --pulses 100
```

The stress tester also supports official firmware. Test reports are saved locally.

## Source and upstream contribution

Base: [AIOC v1.4.1](https://github.com/skuep/AIOC/tree/v1.4.1), commit `dcce84665630e67efafd160d85f1617a27d8bd76`.

Unchanged TinyUSB submodule: `5217cee5de4cd555018da90f9f1bcc87fb1c1d3a`.

The beta package includes the AIOC-only source patch, build instructions and mock tests. No separate TinyUSB patch is required.

Upstream MIT license retained. This is an experimental downstream beta, not an official AIOC release. 

## Notes

Made possible with the help of AI so use with your own discretion.