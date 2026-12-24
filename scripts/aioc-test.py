#!/usr/bin/env python3
"""Basic health check for an AIOC cable attached to a Quansheng UV-K5 family radio (Linux).

Default run (never deliberately keys the radio, never writes any settings):
  USB       cable enumerates with audio, HID, serial and DFU interfaces
  access    current user may open the serial, audio and HID devices
  HID       CM108 report; settings registers if the cable has them (>= 1.3.0)
  serial    Quansheng handshake and repeated EEPROM *reads* over the K1 plug
  audio     capture and (silent) playback at the sample rates in the README

Optional, interactive:
  --rx-audio  you open the squelch; checks that receiver audio reaches the cable
  --ptt       TRANSMITS: keys the radio for a moment with a 1 kHz tone

Needs python3, pyserial and alsa-utils (arecord, aplay, amixer).
Exit status: 0 = no failures, 1 = at least one failure, 2 = could not run.
"""

import argparse
import array
import errno
import fcntl
import glob
import grp
import math
import os
import signal
import struct
import subprocess
import sys
import time

# Interface classes from stm32/aioc-fw/Src/usb_descriptors.c
USB_CLASSES = {"01": "audio", "02": "CDC serial", "03": "HID", "fe": "DFU"}
RATES = (48000, 32000, 24000, 22050, 16000, 12000, 11025, 8000)

# Registers from stm32/aioc-fw/Src/settings.h
REG_MAGIC, REG_IOMUX0, REG_IOMUX1 = 0x00, 0x24, 0x25
REG_FOXHUNT_CTRL, REG_INFO_AUDIO0 = 0xA0, 0xD0
IOMUX0_DEFAULT = 0x404  # CM108 GPIO3 | (DTR=1 and RTS=0)
IOMUX1_DEFAULT = 0x008  # CM108 GPIO4
IOMUX_VPTT = 0x1000     # audio activity keys PTT
IOMUX_ANY_SERIAL = 0xF00
# io.h keeps the PTT state bits in INFO_AUDIO0, not in INFO_AIOC0
PTT1_STATE = 0x10000
CM108_GPIO3 = 0x04

XOR_KEY = bytes.fromhex("166C14E62E910D402135D5401303E980")
SESSION = 0x12345678

results = []


def report(status, name, detail="", hint=""):
    color = {"PASS": 32, "FAIL": 31, "WARN": 33, "SKIP": 33, "INFO": 36}[status]
    tag = f"\033[{color}m{status}\033[0m" if sys.stdout.isatty() else status
    print(f"[{tag}] {name}" + (f": {detail}" if detail else ""))
    if hint:
        print(f"       -> {hint}")
    results.append(status)


def section(title):
    print(f"\n== {title} ==")


def slurp(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return ""


# --------------------------------------------------------------------- USB

class Cable:
    def __init__(self, path):
        def first(pattern):
            found = sorted(glob.glob(path + pattern))
            return os.path.basename(found[0]) if found else None

        self.path = path
        self.serial = slurp(path + "/serial")
        self.classes = {slurp(f) for f in glob.glob(path + "/*:*/bInterfaceClass")}
        tty = first("/*:*/tty/tty*")
        hid = first("/*:*/*/hidraw/hidraw*")
        card = first("/*:*/sound/card*")
        self.tty = tty and "/dev/" + tty
        self.hid = hid and "/dev/" + hid
        self.card = card and card[len("card"):]


def find_cables(usb_id):
    vid, pid = usb_id.lower().split(":")
    return [Cable(d) for d in sorted(glob.glob("/sys/bus/usb/devices/*"))
            if slurp(d + "/idVendor") == vid and slurp(d + "/idProduct") == pid]


def test_usb(cable):
    section("USB")
    report("PASS", "Cable enumerated",
           f"{slurp(cable.path + '/product')}, serial {cable.serial}, "
           f"{slurp(cable.path + '/speed')} Mbit/s")
    for cls, name in USB_CLASSES.items():
        if cls in cable.classes:
            report("PASS", f"{name} interface present")
        else:
            report("FAIL", f"{name} interface missing",
                   hint="HID needs firmware >= 1.2.0; update as described in README.md")
    for name, node in (("serial", cable.tty), ("HID", cable.hid),
                       ("sound card", cable.card)):
        if node is None:
            report("FAIL", f"No kernel {name} device", hint="check `sudo dmesg`")


def can_open(node, name):
    if os.access(node, os.R_OK | os.W_OK):
        report("PASS", f"{name} access", node)
        return True
    group = grp.getgrgid(os.stat(node).st_gid).gr_name
    hint = (f"sudo usermod -aG {group} $USER, then log out and in" if group != "root"
            else "add a udev rule for this device, see the Direwolf manual")
    report("WARN", f"{name} access", f"no permission for {node}", hint)
    return False


def users_of(node):
    """Processes holding `node` open (only those we are allowed to inspect)."""
    holders = set()
    for fd in glob.glob("/proc/[0-9]*/fd/*"):
        try:
            if os.readlink(fd) == node:
                pid = fd.split("/")[2]
                holders.add(f"{slurp(f'/proc/{pid}/comm')} (pid {pid})")
        except OSError:
            pass
    return sorted(holders)


# --------------------------------------------------------------------- HID

class Hid:
    """CM108 output reports and the AIOC register interface, see usb_hid.c."""

    def __init__(self, node):
        self.has_registers = self._has_feature_report(node)
        self.fd = os.open(node, os.O_RDWR | os.O_NONBLOCK)

    def close(self):
        os.close(self.fd)

    @staticmethod
    def _has_feature_report(node):
        """Registers are a HID feature report, added in firmware 1.3.0."""
        name = os.path.basename(node)
        with open(f"/sys/class/hidraw/{name}/device/report_descriptor", "rb") as f:
            desc = f.read()
        i = 0
        while i < len(desc):
            if desc[i] & 0xFC == 0xB0:  # main item "Feature"
                return True
            i += 1 + (0, 1, 2, 4)[desc[i] & 3]
        return False

    @staticmethod
    def _ioctl_nr(nr, size):  # _IOC(READ|WRITE, 'H', nr, size)
        return 3 << 30 | size << 16 | ord("H") << 8 | nr

    def read_reg(self, address):
        # Control word 0 only selects the address: no write, store or reboot strobe.
        buf = bytearray(struct.pack("<BBBI", 0, 0, address, 0))
        fcntl.ioctl(self.fd, self._ioctl_nr(0x06, len(buf)), buf)
        buf = bytearray(7)
        fcntl.ioctl(self.fd, self._ioctl_nr(0x07, len(buf)), buf)
        if buf[2] != address:
            raise OSError(errno.EIO, "wrong register address echoed")
        return struct.unpack_from("<I", buf, 3)[0]

    def gpio(self, value):
        os.write(self.fd, bytes((0, 0, value, 0, 0)))

    def read_gpio(self):
        """GPIO state last set over HID, from the CM108 input report."""
        buf = bytearray(5)
        fcntl.ioctl(self.fd, self._ioctl_nr(0x0A, len(buf)), buf)
        return buf[2]

    def ptt(self):
        """PTT output state, None if this firmware cannot tell."""
        if not self.has_registers:
            return None
        return bool(self.read_reg(REG_INFO_AUDIO0) & PTT1_STATE)


def test_hid(hid):
    """Returns (serial_safe, audio_safe): False if that test could key the radio."""
    section("HID (read only)")
    try:
        gpio = hid.read_gpio()
        report("FAIL" if gpio & CM108_GPIO3 else "PASS", "CM108 report",
               f"GPIO state {gpio:#04x}, PTT " +
               ("IS ASSERTED" if gpio & CM108_GPIO3 else "released"))
    except OSError as e:
        report("FAIL", "CM108 report", str(e))
    if not hid.has_registers:
        report("INFO", "Settings registers", "not in this cable's firmware (1.2.x), PTT "
               "mapping is fixed; optional, added in 1.3.0")
        return True, True
    try:
        magic = struct.pack("<I", hid.read_reg(REG_MAGIC))
        mux0, mux1 = hid.read_reg(REG_IOMUX0), hid.read_reg(REG_IOMUX1)
        fox = hid.read_reg(REG_FOXHUNT_CTRL) & 0xFF  # INTERVAL, 0 = off
        keyed = hid.ptt()
    except OSError as e:
        report("FAIL", "Register read", str(e))
        return True, True

    if magic == b"AIOC":
        report("PASS", "Register read", "magic 'AIOC'")
    else:
        report("FAIL", "Register read", f"unexpected magic {magic!r}")
        return True, True
    if (mux0, mux1) == (IOMUX0_DEFAULT, IOMUX1_DEFAULT):
        report("PASS", "PTT mapping", "firmware defaults (DTR=1/RTS=0, CM108 GPIO3)")
    else:
        report("WARN", "PTT mapping", f"customised: OUT1={mux0:#x} OUT2={mux1:#x}")
    if fox:
        report("WARN", "Fox hunt beacon enabled", f"cable transmits every {fox} s")
    report("FAIL" if keyed else "PASS", "PTT idle", "PTT IS ASSERTED" if keyed else "released")
    serial_safe = not ((mux0 & IOMUX_ANY_SERIAL) & ~0x400 or mux1 & IOMUX_ANY_SERIAL & ~0x400)
    return serial_safe, not (mux0 | mux1) & IOMUX_VPTT


# ------------------------------------------------------------------ serial

def crc16(data):  # CRC-16/XMODEM
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = (crc << 1 ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xFFFF
    return crc


def scramble(data):
    return bytes(b ^ XOR_KEY[i % 16] for i, b in enumerate(data))


def open_port(node):
    import serial
    # Opening raises DTR and RTS together, which does not key firmware >= 1.2.0.
    # pyserial then drops DTR before RTS, so DTR=1/RTS=0 (= PTT) never occurs.
    port = serial.Serial(None, 38400, timeout=0.05, write_timeout=1, exclusive=True)
    port.dtr = port.rts = False
    port.port = node
    port.open()
    time.sleep(0.1)
    port.reset_input_buffer()
    return port


def request(port, cmd, body, reply_cmd, timeout=1.0):
    """Send one Quansheng command, return the reply body, or None."""
    msg = struct.pack("<HH", cmd, len(body)) + body
    frame = scramble(msg + struct.pack("<H", crc16(msg)))
    port.reset_input_buffer()
    port.write(b"\xab\xcd" + struct.pack("<H", len(msg)) + frame + b"\xdc\xba")
    rx, deadline = b"", time.monotonic() + timeout
    while time.monotonic() < deadline:
        rx += port.read(max(1, port.in_waiting))
        start = rx.find(b"\xab\xcd")
        while start >= 0:
            if len(rx) < start + 4:
                break
            size = struct.unpack_from("<H", rx, start + 2)[0]
            end = start + 4 + size + 4
            if size <= 256 and len(rx) < end:
                break
            if size <= 256 and rx[end - 2:end] == b"\xdc\xba":
                data = scramble(rx[start + 4:end - 4])
                if len(data) >= 4 and struct.unpack_from("<H", data)[0] == reply_cmd:
                    return data[4:]
            start = rx.find(b"\xab\xcd", start + 2)
    request.last_rx = rx
    return None


request.last_rx = b""


def hello(port):
    body = request(port, 0x0514, struct.pack("<I", SESSION), 0x0515)
    return body and body[:16].split(b"\0")[0].decode("ascii", "replace")


def read_eeprom(port, offset, size):
    body = request(port, 0x051B, struct.pack("<HBBI", offset, size, 0, SESSION), 0x051C)
    if body is None or len(body) != size + 4 or body[:3] != struct.pack("<HB", offset, size):
        return None
    return body[4:]


def test_serial(node, rounds):
    section("Serial link to radio (read only)")
    try:
        port = open_port(node)
    except (OSError, ValueError) as e:
        report("FAIL", "Open serial port", str(e))
        return
    with port:
        version = None
        for _ in range(3):  # the first bytes may only wake a radio in power save
            version = hello(port)
            if version is not None:
                break
        if version is None:
            got = request.last_rx
            if got:
                detail = f"{len(got)} unexpected byte(s): {got[:16].hex(' ')}"
            else:
                detail = "no reply"
            report("FAIL", "Radio handshake", detail,
                   "radio on and in normal mode? push the K1 plug fully in; "
                   "check TRS solder joints (README, How To Assemble)")
            return
        report("PASS", "Radio handshake", f"radio firmware '{version}'")

        good, blocks = 0, {}
        mismatch = False
        for i in range(rounds):
            offset = (i % 4) * 0x80
            data = read_eeprom(port, offset, 0x80)
            if data is not None:
                good += 1
                mismatch |= blocks.setdefault(offset, data) != data
        detail = f"{good}/{rounds} blocks of 128 bytes"
        if good == rounds and not mismatch:
            report("PASS", "Link reliability", detail + ", repeat reads identical")
        else:
            report("FAIL", "Link reliability", detail + (", data differs" if mismatch else ""),
                   "intermittent contact: wiggle/reseat the plug, re-melt the TRS joints")


# ------------------------------------------------------------------- audio

def pcm(card):
    return f"hw:{card},0"


def capture(card, rate, seconds):
    """Returns (samples, elapsed, error)."""
    count = int(rate * seconds)
    start = time.monotonic()
    try:
        p = subprocess.run(["arecord", "-q", "-D", pcm(card), "-t", "raw", "-f", "S16_LE",
                            "-c", "1", "-r", str(rate), "-s", str(count)],
                           capture_output=True, timeout=seconds + 5)
    except subprocess.TimeoutExpired:
        return array.array("h"), 0, "timed out, no audio data from cable"
    elapsed = time.monotonic() - start
    samples = array.array("h", p.stdout[:len(p.stdout) // 2 * 2])
    if sys.byteorder == "big":
        samples.byteswap()
    error = p.stderr.decode(errors="replace").strip()
    if p.returncode == 0 and len(samples) < count:
        error = error or f"short read, {len(samples)}/{count} samples"
    elif p.returncode and not error:
        error = f"arecord exit status {p.returncode}"
    return samples, elapsed, error


def play(card, rate, samples):
    """Start playback, returns the process. Feed it with communicate(data)."""
    p = subprocess.Popen(["aplay", "-q", "-D", pcm(card), "-t", "raw", "-f", "S16_LE",
                          "-c", "1", "-r", str(rate)],
                         stdin=subprocess.PIPE, stderr=subprocess.PIPE)
    if sys.byteorder == "big":
        samples = array.array("h", samples)
        samples.byteswap()
    return p, samples.tobytes()


def dbfs(value):
    return 20 * math.log10(max(value, 0.01) / 32768)


def level(samples):
    """(AC RMS in dBFS, peak in dBFS, DC offset)"""
    dc = sum(samples) / len(samples)
    rms = math.sqrt(sum((s - dc) ** 2 for s in samples) / len(samples))
    return dbfs(rms), dbfs(max(abs(s) for s in samples)), dc


def audio_hint(error):
    return "another program is using the sound card" if "busy" in error.lower() else ""


def test_audio(card, playback_safe):
    section("Audio")
    mixer = subprocess.run(["amixer", "-c", card], capture_output=True, text=True).stdout
    if "[off]" in mixer or "[0%]" in mixer:
        report("WARN", "Mixer", "a channel is muted or at 0%", f"alsamixer -c {card}")
    elif "%]" in mixer:
        report("PASS", "Mixer", "nothing muted")

    samples, _, error = capture(card, 48000, 2)
    if error:
        report("FAIL", "Capture 48000 Hz", error, audio_hint(error))
    else:
        rms, peak, dc = level(samples[4800:])  # skip start-up transient
        detail = f"RMS {rms:.1f} dBFS, peak {peak:.1f} dBFS, DC {dc:.0f}"
        if min(samples) == max(samples):
            report("FAIL", "Capture 48000 Hz", "stream runs but every sample is identical")
        elif peak > -0.1:
            report("WARN", "Capture 48000 Hz", detail + " (clipping)", "turn the volume down")
        else:
            report("PASS", "Capture 48000 Hz", detail)
        report("INFO", "Receiver audio contact not proven by this", "use --rx-audio")

    bad = []
    for rate in RATES[1:]:
        _, _, error = capture(card, rate, 0.5)
        if error:
            bad.append(f"{rate} Hz ({error})")
    if bad:
        report("FAIL", "Capture at other rates", "; ".join(bad))
    else:
        report("PASS", "Capture at other rates", ", ".join(map(str, RATES[1:])) + " Hz")

    if not playback_safe:
        report("SKIP", "Playback", "virtual PTT is mapped, playing audio could transmit")
        return
    # Silence, so that a radio with VOX enabled is not keyed.
    p, data = play(card, 48000, array.array("h", bytes(2 * 48000)))
    start = time.monotonic()
    try:
        _, err = p.communicate(data, timeout=6)
    except subprocess.TimeoutExpired:
        p.kill()
        p.communicate()
        report("FAIL", "Playback 48000 Hz", "timed out, cable does not consume audio")
        return
    elapsed, error = time.monotonic() - start, err.decode(errors="replace").strip()
    if p.returncode or error:
        report("FAIL", "Playback 48000 Hz", error or f"exit {p.returncode}", audio_hint(error))
    elif not 0.7 < elapsed < 2:
        report("WARN", "Playback 48000 Hz", f"1 s of audio took {elapsed:.2f} s")
    else:
        report("PASS", "Playback 48000 Hz", "1 s of silence consumed in real time")


def test_rx_audio(card):
    section("Receiver audio (interactive)")
    input("Turn the volume to about half, keep the squelch CLOSED (radio quiet), press Enter ")
    quiet, _, e1 = capture(card, 48000, 2)
    input("Now OPEN the squelch (hold the monitor key, or set SQL 0) so it hisses, press Enter ")
    noisy, _, e2 = capture(card, 48000, 2)
    if e1 or e2:
        report("FAIL", "Receiver audio", e1 or e2, audio_hint(e1 or e2))
        return
    a, b = level(quiet[4800:])[0], level(noisy[4800:])[0]
    detail = f"quiet {a:.1f} dBFS, open squelch {b:.1f} dBFS"
    if b - a >= 10:
        report("PASS", "Receiver audio", detail)
    else:
        report("FAIL", "Receiver audio", detail,
               "raise the volume; if unchanged, reseat the plug or check the speaker contact")


# --------------------------------------------------------------------- PTT

def ask(question):
    return input(question + " [y/N] ").strip().lower().startswith("y")


def key_and_check(name, key, unkey, hid, card, seconds):
    tone = array.array("h", (int(8000 * math.sin(2 * math.pi * 1000 * i / 48000))
                             for i in range(int(48000 * seconds))))
    asserted = released = None
    player = None
    print(f"\nTransmitting now: {name} PTT ...")
    error = ""
    try:
        key()
        time.sleep(0.2)
        asserted = hid.ptt() if hid else None
        player, data = play(card, 48000, tone)
        try:
            error = player.communicate(data, timeout=seconds + 1)[1].decode(errors="replace")
        except subprocess.TimeoutExpired:
            error = "playback timed out"
    finally:
        unkey()
        if player and player.poll() is None:
            player.kill()
            player.communicate()
    time.sleep(0.2)
    if hid:
        state = hid.ptt()
        released = None if state is None else not state
    if asserted is not None:
        report("PASS" if asserted and released else "FAIL", f"{name} PTT output of cable",
               f"asserted={asserted}, released={released}")
    if error.strip():
        report("FAIL", f"{name} tone playback", error.strip())
    if ask("Did the radio transmit (red LED / TX indicator) and then stop?"):
        report("PASS", f"{name} PTT keys the radio")
    else:
        report("FAIL", f"{name} PTT keys the radio",
               hint="reseat the plug; check the radio's TX lock / busy lockout; the pin is "
                    "shared with serial data, so a passing serial test points at settings")


def test_ptt(cable, hid, serial_ok, seconds):
    section("PTT (TRANSMITS)")
    print(f"This keys the radio for about {seconds:g} s per PTT method, with a 1 kHz tone, on\n"
          "whatever frequency the radio currently shows. Use a frequency you are licensed\n"
          "for and that is clear, low power, and an antenna or dummy load.")
    if input("Type TX to transmit, anything else to skip: ").strip() != "TX":
        report("SKIP", "PTT", "not confirmed")
        return
    print("Waiting 8 s: Quansheng firmware blocks TX for 6 s after serial traffic ...")
    time.sleep(8)
    if serial_ok:
        try:
            with open_port(cable.tty) as port:
                key_and_check("Serial (DTR)", lambda: setattr(port, "dtr", True),
                              lambda: setattr(port, "dtr", False), hid, cable.card, seconds)
        except OSError as e:
            report("FAIL", "Serial (DTR) PTT", str(e))
    else:
        report("SKIP", "Serial (DTR) PTT", "serial port not usable")
    if hid:
        try:
            key_and_check("CM108 (HID)", lambda: hid.gpio(CM108_GPIO3),
                          lambda: hid.gpio(0), hid, cable.card, seconds)
        except OSError as e:
            report("FAIL", "CM108 (HID) PTT", str(e))
    else:
        report("SKIP", "CM108 (HID) PTT", "no HID access")
    print("\nTransmitting is finished, no more tones will be sent.")
    if ask("Did a second receiver play the 1 kHz tone during the test(s) above "
           "(N if you had none)?"):
        report("PASS", "Transmit audio")
    else:
        report("INFO", "Transmit audio not confirmed")


# -------------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--serial", help="USB serial number, if several cables are attached")
    ap.add_argument("--usb-id", default="1209:7388", metavar="VID:PID",
                    help="if changed in the cable's settings (default: %(default)s)")
    ap.add_argument("--rounds", type=int, default=20, help="EEPROM block reads (default: 20)")
    ap.add_argument("--no-radio", action="store_true",
                    help="skip the Quansheng serial test (no or other radio)")
    ap.add_argument("--rx-audio", action="store_true", help="interactive receiver audio test")
    ap.add_argument("--ptt", action="store_true", help="interactive PTT test, TRANSMITS")
    ap.add_argument("--ptt-seconds", type=float, default=2, help="1 to 5 (default: 2)")
    args = ap.parse_args()
    if args.usb_id.count(":") != 1:
        ap.error("--usb-id must look like 1209:7388")
    if args.rounds < 1:
        ap.error("--rounds must be at least 1")
    if not 1 <= args.ptt_seconds <= 5:
        ap.error("--ptt-seconds must be between 1 and 5")
    if (args.ptt or args.rx_audio) and not sys.stdin.isatty():
        ap.error("--ptt and --rx-audio need an interactive terminal")
    try:
        import serial  # noqa: F401
    except ImportError:
        ap.error("pyserial is missing: apt install python3-serial")

    # Make sure `finally` blocks release PTT when we are terminated.
    for sig in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, lambda *_: sys.exit(2))

    cables = find_cables(args.usb_id)
    if args.serial:
        cables = [c for c in cables if c.serial == args.serial]
    if not cables:
        section("USB")
        report("FAIL", "Cable not found", f"no matching USB device {args.usb_id}",
               "try another USB cable (some are charge-only) or port; see README, How To Program")
        return 1
    if len(cables) > 1:
        ap.error("several cables attached, use --serial: "
                 + ", ".join(c.serial for c in cables))
    cable = cables[0]
    test_usb(cable)

    section("Device access")
    tty_ok = bool(cable.tty) and can_open(cable.tty, "Serial")
    hid_ok = bool(cable.hid) and can_open(cable.hid, "HID")
    audio_ok = bool(cable.card) and can_open(f"/dev/snd/pcmC{cable.card}D0c", "Audio")
    if tty_ok:
        holders = users_of(cable.tty)
        if holders:
            tty_ok = False
            report("WARN", "Serial port in use", ", ".join(holders), "stop it and retry")

    hid = None
    serial_safe = audio_safe = True
    try:
        if hid_ok:
            hid = Hid(cable.hid)
            serial_safe, audio_safe = test_hid(hid)
        if "03" not in cable.classes:
            serial_safe = False  # firmware < 1.2.0 keys on DTR alone, i.e. on open
        if tty_ok and not serial_safe:
            tty_ok = False
            report("SKIP", "Serial", "with this firmware/PTT mapping, opening the port "
                                     "could key the radio")
        if args.no_radio:
            pass
        elif tty_ok:
            test_serial(cable.tty, args.rounds)
        else:
            report("SKIP", "Serial link to radio", "port not usable, see above")
        if audio_ok:
            test_audio(cable.card, audio_safe)
            if args.rx_audio:
                test_rx_audio(cable.card)
        else:
            report("SKIP", "Audio", "device not usable, see above")
        if args.ptt:
            if audio_ok:
                test_ptt(cable, hid, tty_ok, args.ptt_seconds)
            else:
                report("SKIP", "PTT", "needs a working sound card")
    finally:
        if hid:
            hid.close()

    count = {s: results.count(s) for s in ("PASS", "WARN", "SKIP", "FAIL")}
    print("\n" + ", ".join(f"{n} {s.lower()}" for s, n in count.items()))
    return 1 if count["FAIL"] else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyboardInterrupt, EOFError):
        print("\naborted")
        sys.exit(2)
