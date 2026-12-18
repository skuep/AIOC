# AIOC Exp2 Beta1 — stereo USB TX and VPTT lookahead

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

- **Stereo USB playback (TX).** TX is downmixed to the original mono DAC, or the left/right channel can be selected. No hardware changes or stereo RF transmission.
- **Configurable VPTT lookahead, 0–200 ms** (default 0 ms). Detect audio before the delayed output giving the radio time to key up. A 200 ms delay adds 200 ms of audio latency.

**Improved USB audio FIFO access, clock feedback, stream reopen/drain and suspend/reset handling.** Small changes in PTT source arbitration, sample-clock hang times, optional 1–3600 s TX timeout (0 = disabled), UART buffering/error handling and HID state handling.
Added read-only diagnostics for FIFO/USB PMA health, losses, PTT, UART, reset flags, stack and estimated audio ISR load.

## Comparison with upstream v1.4.1

| Feature / resource | Official v1.4.1 | Exp2 Beta1 |
|---|---:|---:|
| USB TX / RX channels | 1 / 1 | 2 / 1 |
| USB TX / RX software FIFO | 1 / 1 KiB | 2 / 1 KiB |
| VPTT audio lookahead | No | 0–200 ms |
| CDC endpoint max packet | 64 B | 32 B |
| Static SRAM incl. alignment | 6,036 B | 27,364 B |
| Linker SRAM budget | 16 KiB | 32 KiB |
| Flash used, excluding EEPROM image | 55,512 B | 61,288 B |
| Minimum reserved stack | 256 B | 2,048 B |
| SRAM available above static allocation | 10,348 B | 5,404 B |
| USB PMA usage | Not measured | 508/512 B |

Both builds measured locally with the same ARM GCC 14.2.1 / newlib toolchain, `-O3` and section garbage collection. USB PMA has only 4 B unallocated in this layout. 

## Validation and known limitations

Physical validation used AIOC HW 1.0 (STM32F302CBT6), Windows WASAPI and Raspberry Pi 5 Linux ALSA, 48 kHz, stereo playback.

- 900 s full duplex, 50 reopen cycles and 100 VPTT pulses: Windows **72 PASS / 1 FAIL / 3 SKIP**; Linux **8 PASS / 65 WARN / 0 FAIL / 3 SKIP**. Windows full duplex reported zero TX underruns, RX drops, overflows or host audio status errors. Sampled TX FIFO peaks: 1,172 B (57.2%) Windows; 1,164 B (56.8%) Linux. No PMA errors or new USB bus resets during either run. Some Linux warnings occurred in trailing runs at stream close so no analog impact on the audio. Probably the way ALSA driver is designed. So far so good.
- Windows DTR/RTS combined-state mismatch also reproduced on official v1.4.1. Maybe some Windows driver problem? 
- BF-888S programming, normal software DFU downgrade to official v1.4.1 and upgrade back, SSTV including repeated/aborted starts without any issues.

Other AIOC hardware revisions, broader Android coverage, complete UART loopback and physical analog/PTT verification remain to be tested. The stress script does not automatically test RF or DFU flashing so keep a known rollback image. Please test and report back.

## Configuration and testing

Save your settings before flashing. The upstream-style BIN includes the blank settings sector. Enter DFU Runtime using the normal AIOC workflow, then use the firmware file with your normal DFU tool at `0x08000000`. If USB enumeration or boot fails, physical bootloader recovery may be necessary.

Example settings for SSTV (adjust prekey to the radio; changes take effect after reopening playback). Disconnect the radio and close other AIOC apps before the stress script.

```sh
python -m pip install hidapi numpy sounddevice pyserial
python aioc-exp2-config-alpha8.py --vptt-ptt1 --prekey-ms 200 --tail-ms 150 --store
python aioc-stress-test-v1.5.py --radio-disconnected --duration 300 --cycles 20 --pulses 50
```

## Source and upstream contribution

Base: [AIOC v1.4.1](https://github.com/skuep/AIOC/tree/v1.4.1), commit `dcce84665630e67efafd160d85f1617a27d8bd76`.
The release includes cumulative AIOC and TinyUSB patches, build instructions and host/mock tests in `source/`. Run `bash source/build.sh` (with the ARM GCC toolchain installed) and follow `PR-APPLY.md` for the submodule changes. The build intentionally retains the Alpha8 filename because the distributed Beta1 BIN is just a renamed copy.

Upstream MIT license retained. This is an experimental downstream beta, not an official AIOC release.

## Notes

Made possible with the help of AI so use with your own discretion.