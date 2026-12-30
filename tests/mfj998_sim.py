"""A simulated MFJ-998 on a pty, for tests/test_mfj998.py.

What it models is what the captures showed (mfj998protocol.h, the v0.7
handoff of 2026-12-20). Where the cause of a failure is not known, the model
is an assumption, named as such:

- Asleep, any byte wakes it: FA ~4.5 ms later. A byte within 10 ms after its
  own FB is not heard (assumption: "every failed model query followed FB").
- Awake with no RF it sleeps (FB) ~98 ms after the last byte it received,
  plus 0-40 ms (the captures' reply-to-sleep spread). A 00 while awake does
  not bring an FA: a host that waits for FA there waits in vain (the v0.5
  overlap at 09:24:38).
- With RF it stays awake and sends a status record every 200 ms (auto-status
  00 02). A frame that starts within 12 ms before or 3 ms after a record is
  lost, no reply (assumption: the firmware is busy sending; the handoff
  lists it as one possible cause of the on-air losses).
- Replies 15-40 ms after a frame. Serial rate: bytes at another rate than
  the tuner's are garbage both ways (the pty's speed is read each time).

Everything it saw and did is in .events: (t, kind, detail).
"""

import heapq
import os
import random
import select
import termios
import threading
import time
import tty

BAUD_CODES = {4800: 0, 9600: 1, 19200: 2, 38400: 3, 57600: 4}
SPEEDS = {termios.B4800: 4800, termios.B9600: 9600, termios.B19200: 19200,
          termios.B38400: 38400, termios.B57600: 57600}


def frame(b1, b2, b3, b4):
    ck = (-(b1 + b2 + b3 + b4)) & 0xFF
    return bytes([0xFE, 0xFE, b1, b2, b3, b4, ck, 0xFD])


def bcd(v):
    """Tenths of a watt as the 998 sends them; from 1000 W the high
    nibble is A and the rest are whole watts over 1000 (A6 00 = 1600 W)."""
    v = int(v)
    if v >= 10000:
        w = min(v // 10 - 1000, 600)
        return 0xA0 | (w // 100 % 10), ((w // 10 % 10) << 4 | (w % 10))
    return ((v // 1000 % 10) << 4 | (v // 100 % 10)), ((v // 10 % 10) << 4 | (v % 10))


class Tuner:
    def __init__(self, baud=4800, seed=1, idle_records=True):
        self.rng = random.Random(seed)
        self.idle_records = idle_records
        self.records_every = 1                 # idle reports after one wake in N (the tuner skips some)
        self.trailing_1043 = True              # a power report after each 10 43 reply
        self.wake_count = 0
        self.deaf_wakes = 0                    # wake bytes it will miss while asleep
        self.next_idle_record = None
        self.idle_until = 0.0
        self.baud = baud
        self.master, slave = os.openpty()
        tty.setraw(self.master)
        self.slave_path = os.ttyname(slave)
        self.slave = slave                     # kept open: no EIO, and its speed is the host's
        self.t0 = time.monotonic()
        self.events = []
        self.q = []                            # (time, seq, action)
        self.seq = 0
        self.lock = threading.RLock()
        # state
        self.awake = False
        self.rf = False
        self.rf_watts = 0.0
        self.last_rx = 0.0
        self.last_fb = -1.0
        self.fb_at = None
        self.next_record = None
        self.record_times = []
        self.rx = bytearray()
        self.frame_start = None
        self.cs, self.ls, self.side, self.network = 46, 7, 0, 1
        self.saved = None
        self.ant, self.relay, self.mode, self.sticky = 0, 1, 1, 0
        self.telemetry = (0x00, 0x02)
        self.freq_khz = 7255
        self.tuning = False
        self.drop_next_write = False
        self.late_next_read_ms = 0
        self.frames_received = []              # (t, bytes, outcome)
        self.running = True
        self.host_bytes = []
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    # --- helpers -------------------------------------------------------
    def now(self):
        return time.monotonic() - self.t0

    def log(self, kind, detail=""):
        self.events.append((round(self.now() * 1000, 1), kind, detail))

    def at(self, delay_s, fn):
        with self.lock:
            self.seq += 1
            heapq.heappush(self.q, (self.now() + delay_s, self.seq, fn))

    def host_baud(self):
        try:
            return SPEEDS.get(termios.tcgetattr(self.slave)[5], 0)
        except termios.error:
            return 0

    def send(self, data, kind):
        if self.host_baud() != self.baud:
            data = bytes([0x80 | (b & 0x0F) for b in data])    # garbage at the wrong rate
        try:
            os.write(self.master, data)
        except OSError:
            return
        self.log("tx", kind + " " + data.hex(" ").upper())

    # --- the tuner ---------------------------------------------------------
    def wake(self, by):
        if self.awake:
            return
        self.awake = True
        self.log("wake", by)
        self.send(b"\xFA", "FA")
        # Power reports on: no-power records every ~230 ms for ~2 s after a
        # wake, asleep or not (2026-12-20 log: 35.55-37.45 after the first
        # wake, then nothing until RF).
        self.wake_count += 1
        if self.wake_count % self.records_every == 0:
            self.idle_until = self.now() + 1.9
            if self.next_idle_record is None:
                self.next_idle_record = self.now() + 0.012
        if not self.rf:
            self.arm_sleep()

    def arm_sleep(self):
        if self.rf:
            self.fb_at = None
            return
        self.fb_at = max(self.last_rx + 0.098 + self.rng.uniform(0, 0.040), self.now() + 0.005)

    def sleep(self):
        if not self.awake or self.rf:
            return
        self.awake = False
        self.fb_at = None
        self.last_fb = self.now()
        self.send(b"\xFB", "FB")

    def record(self, fwd10=0, ref10=0):
        f_hi, f_lo = bcd(fwd10)
        r_hi, r_lo = bcd(ref10)
        flags = 0x1C | (0x20 if self.mode else 0) | (0x01 if self.ant else 0)
        if not self.network:
            flags &= ~0x10
        if not self.relay:
            flags &= ~0x0C                 # 11 06 off clears both amp bits (station table 2026-12-21)
        self.record_times.append(self.now())
        self.send(bytes([0xFF, f_hi, f_lo, r_hi, r_lo, flags]), "record")

    def bad_record(self):
        """A power report with a non-BCD digit (handoff rule 9)."""
        with self.lock:
            self.send(bytes([0xFF, 0x00, 0x0A, 0x00, 0x00, 0x1C]), "record")

    def rf_on(self, watts=10.0):
        with self.lock:
            self.rf, self.rf_watts = True, watts
            if not self.awake:
                self.awake = True
                self.log("wake", "rf")
                self.send(b"\xFA", "FA")
            self.fb_at = None
            self.record(0, 0)                  # key-down record: the previous over
            self.next_record = self.now() + 0.200

    def rf_off(self):
        with self.lock:
            self.rf = False
            self.next_record = None
            self.record(0, 0)
            self.last_rx = self.now()
            self.arm_sleep()

    def front_panel_l_up(self):
        with self.lock:
            self.ls += 1
            self.wake("front panel")
            self.record(0, 0)
            self.last_rx = self.now()
            self.arm_sleep()

    def panel(self, change=None, record=True, fwd10=0):
        """A front-panel key with no RF (handoff 2026-12-22, captures of
        2026-12-15): FA, an FF report or not (four of six L presses were FA FB
        only), FB about 100 ms later. change: l+ l- c+ c- ant net mode."""
        with self.lock:
            if change == "l+": self.ls += 1
            elif change == "l-": self.ls = max(0, self.ls - 1)
            elif change == "c+": self.cs += 1
            elif change == "c-": self.cs = max(0, self.cs - 1)
            elif change == "ant": self.ant ^= 1
            elif change == "net": self.network ^= 1
            elif change == "mode": self.mode ^= 1
            saved = self.idle_records
            self.idle_records = record      # a burst without FF: no idle reports either
            self.wake("front panel")
            self.idle_records = saved
            if not record:
                self.next_idle_record = None
            else:
                self.record(fwd10, 0)
            self.last_rx = self.now()
            self.arm_sleep()

    def flags_record(self, fwd10=0):
        """One FF report now (the tuner awake or not) - a flag change seen."""
        with self.lock:
            self.record(fwd10, 0)

    def requests(self, since=0.0):
        """Frames the host sent since `since` (s), by first two bytes."""
        return [(t, f[2:4].hex(" ").upper()) for t, f, _ in self.frames_received if t >= since]

    def on_byte(self, b):
        t = self.now()
        self.host_bytes.append(t)            # everything the host puts on the line
        if self.host_baud() != self.baud:
            # Another rate: a wake edge at most, never a frame.
            if not self.awake and t - self.last_fb > 0.010:
                self.at(0.0045, lambda: self.wake("garbled byte"))
            self.last_rx = t
            self.rx.clear()
            return
        if not self.awake:
            if t - self.last_fb <= 0.010:
                self.log("deaf", "byte %02X %.1f ms after FB" % (b, (t - self.last_fb) * 1000))
                return
            self.last_rx = t
            if b == 0x00 and self.deaf_wakes > 0:
                self.deaf_wakes -= 1
                self.log("deaf", "wake byte missed")
            elif b == 0x00:
                self.at(0.0045, lambda: self.wake("host 00"))
                return
        self.last_rx = t
        if self.awake and not self.rf:
            self.arm_sleep()
        if not self.rx and b == 0x00:
            if self.awake and not self.rf:
                self.log("wake_while_awake", "00 while awake: no FA")
            return
        if not self.rx and b != 0xFE:
            return
        if not self.rx:
            self.frame_start = t
        self.rx.append(b)
        if len(self.rx) == 8:
            data = bytes(self.rx)
            self.rx.clear()
            self.on_frame(data, self.frame_start)

    def on_frame(self, f, t_start):
        if f[0] != 0xFE or f[1] != 0xFE or f[7] != 0xFD or (sum(f[2:7]) & 0xFF):
            self.frames_received.append((t_start, f, "bad"))
            return
        if self.rf and any(r - 0.012 <= t_start <= r + 0.003 for r in self.record_times[-3:]) \
                or (self.rf and self.next_record and self.next_record - 0.012 <= t_start <= self.next_record):
            self.frames_received.append((t_start, f, "collision"))
            self.log("lost", "collision with a record " + f.hex(" ").upper())
            return
        b1, b2, b3, b4 = f[2], f[3], f[4], f[5]
        write = b1 in (0x02, 0x03, 0x04, 0x05, 0x06, 0x21, 0x30)
        if write and self.drop_next_write:
            self.drop_next_write = False
            self.frames_received.append((t_start, f, "dropped"))
            self.log("lost", "dropped write " + f.hex(" ").upper())
            return
        reply = self.answer(b1, b2, b3, b4)
        self.frames_received.append((t_start, f, "answered" if reply else "silent"))
        if reply is None:
            return
        delay = self.rng.uniform(0.015, 0.040)
        if not write and self.late_next_read_ms:
            delay = self.late_next_read_ms / 1000.0
            self.late_next_read_ms = 0
        self.at(delay, lambda r=reply: self._reply(r))

    def _reply(self, r):
        self.send(r, "reply")
        if r[2] == 0x10 and r[3] == 0x43 and not self.rf and self.trailing_1043:
            # A 10 43 read brings a power report after it (the handoff's
            # way to refresh stale 0 W evidence).
            self.at(0.012, lambda: self.record(0, 0))
        if self.awake and not self.rf:
            self.last_rx = max(self.last_rx, self.now() - 0.050)
            self.arm_sleep()

    def answer(self, b1, b2, b3, b4):
        cpf = int(self.cs * 31 // 2)
        lh = int(self.ls * 9.5)
        if b1 == 0x10:
            v = {0x41: bcd(cpf), 0x42: bcd(lh), 0x43: (1 if self.network else 0, 0), 0x44: (1, 0),
                 0x40: (0, 0x12) if self.rf else (0, 0x10)}.get(b2)
            return frame(0x10, b2, *v) if v else frame(0, 1, 2, 0)
        if b1 == 0x11:
            if b2 == 0x80:
                d, rest = divmod(self.freq_khz, 10000)
                return frame(0x11, 0x80 + d, *bcd(rest))
            v = {0x00: bcd(self.cs), 0x01: bcd(self.ls), 0x02: (self.side, 0), 0x03: (self.ant, 0),
                 0x05: (self.sticky, 0), 0x06: (self.relay, 0), 0x08: (0x15, 0), 0x14: (self.mode, 0),
                 0x15: (BAUD_CODES[self.baud], 0), 0x16: self.telemetry}.get(b2)
            return frame(0x11, b2, *v) if v else frame(0, 1, 2, 0)
        n = int("%02X%02X" % (b3, b4)) if b1 in (0x02, 0x03) else 0
        if b1 == 0x02 and b2 <= 1:
            self.cs = max(0, self.cs + (n if b2 == 0 else -n))
            return frame(0x02, b2, *bcd(self.cs))
        if b1 == 0x03 and b2 <= 1:
            self.ls = max(0, self.ls + (n if b2 == 0 else -n))
            return frame(0x03, b2, *bcd(self.ls))
        if b1 == 0x04 and b2 == 0:
            self.side ^= 1
            return frame(0x04, 0, self.side, 0)
        if b1 == 0x05 and b2 == 0x01:
            if self.network:
                self.saved = (self.cs, self.ls)
                self.cs = self.ls = 0
                self.network = 0
                return frame(0x05, 0x01, 0, 0)
            self.network = 1
            if self.saved:
                self.cs, self.ls = self.saved
            return frame(0x05, 0x01, 1, 0)
        if b1 == 0x06 and b2 == 0x01:
            if not self.rf:
                self.at(0.8, lambda: self.send(frame(0x06, 0, 0, 0x10), "tune result"))
                return None
            self.tuning = True
            self.at(1.5, self._tune_done)
            return frame(0x06, 0x01, 0, 0)
        if b1 == 0x30:
            return frame(0x30, 0, 0, 0)
        if b1 == 0x21:
            if b2 == 0x16:
                self.telemetry = (b3, b4)
            elif b2 == 0x03:
                self.ant = b3
            elif b2 == 0x06:
                self.relay = b3
                self.sticky = 0                # the manual: changing it turns StickyTune off
            elif b2 == 0x14:
                self.mode = b3
            return frame(0x21, b2, b3, b4)
        return frame(0, 1, 1, 0)

    tune_result = 0x10                     # 06 00 00 rr: the SWR it ended with, x10 (BCD)

    def auto_tune(self, secs=1.2, announce=True):
        """The tuner starts a tune by itself (AUTO on key-up): 06 01 01 00."""
        with self.lock:
            self.tuning = True
            if announce:
                self.send(frame(0x06, 0x01, 0x01, 0), "auto tune start")
            self.at(secs, self._tune_done)

    def _tune_done(self):
        self.tuning = False
        self.cs += 3
        self.send(frame(0x06, 0, 0, self.tune_result), "tune finished")

    def _run(self):
        while self.running:
            with self.lock:
                now = self.now()
                due = []
                while self.q and self.q[0][0] <= now:
                    due.append(heapq.heappop(self.q)[2])
                for fn in due:
                    fn()
                if self.fb_at is not None and now >= self.fb_at and not self.rf:
                    self.sleep()
                if self.rf and self.next_record and now >= self.next_record:
                    self.next_record += 0.200
                    if not self.tuning:            # silent while it tunes (station logs)
                        self.record(int(self.rf_watts * 10), 0)
                if (not self.rf and self.telemetry and self.idle_records and self.next_idle_record is not None
                        and now >= self.next_idle_record):
                    self.next_idle_record = now + 0.230 if now + 0.230 < self.idle_until else None
                    self.record(0, 0)
                deadlines = [x for x in (self.q[0][0] if self.q else None, self.fb_at,
                                         self.next_record if self.rf else None,
                                         self.next_idle_record if (self.idle_records and not self.rf) else None) if x is not None]
                timeout = max(0.0, min(deadlines) - now) if deadlines else 0.05
            r, _, _ = select.select([self.master], [], [], min(timeout, 0.05))
            if r:
                try:
                    data = os.read(self.master, 256)
                except OSError:
                    data = b""
                with self.lock:
                    for b in data:
                        self.on_byte(b)

    def stop(self):
        self.running = False
        self.thread.join(1)
        for fd in (self.master, self.slave):
            try:
                os.close(fd)
            except OSError:
                pass
