#!/usr/bin/env python3
"""The web flasher's stamp exchange over USB serial, from a computer, for the
bench (RETICULUM_BEHAVIOUR.md 10.5).

It speaks the frames docs/stamp-exchange.js speaks; the board's side is
lib/microReticulum/src/StampExchange.h. By default it asks the board which
of its own announces need a stamp, finds each with hashlib on every core,
gives it, and asks again.

  stamp_exchange.py --mac 14:C1:9F:CE:1B:E8            ask, search, give, ask again
  stamp_exchange.py --mac ... --ask                    only ask
  stamp_exchange.py --mac ... --wrong                  give a stamp not worth 25 for the
                                                       first announce listed: expect a refusal
  stamp_exchange.py --mac ... --unknown                give a stamp for a hash the board
                                                       doesn't list: expect a refusal
  stamp_exchange.py --mac ... --bridge                 pass bytes between stdin/stdout and
                                                       the port (tests/web/exchange_bridge.mjs)
  stamp_exchange.py --mac ... --follow 3600 --log F    only log the board's output

--log FILE appends the board's log lines as "<epoch> <line>", the node log
format tests/bench_contracts.py reads. Exits 0 when the board answered as
expected.
"""

import argparse
import hashlib
import multiprocessing
import os
import queue
import sys
import threading
import time

import serial
from serial.tools import list_ports

ASK, GIVE = 0xA0, 0xA1
STARTING, READY = 0x00, 0x01
ACCEPTED, NOT_WORTH, NOT_WAITING = 0x01, 0x02, 0x03
ANSWERS = {ACCEPTED: "accepted", NOT_WORTH: "refused: not worth 25", NOT_WAITING: "refused: not waiting for a stamp"}

FEND, FESC, TFEND, TFESC = 0xC0, 0xDB, 0xDC, 0xDD
STAMP_SIZE, HASH_SIZE, MATERIAL_SIZE = 14, 16, 90
MAX_ENTRIES = 2
WORTH_25 = 1 << 231


def open_port(device, timeout):
    """Opens the port without restarting the board. An ESP32-S3's USB serial
    resets the chip while RTS is high and DTR low. The port opens with both
    high; lowering RTS first never passes through that state, where
    pyserial's own order (DTR first) does."""
    s = serial.Serial(device, 115200, timeout=timeout)
    try:
        s.rts = False
        s.dtr = False
    except OSError:
        pass   # a port without modem lines, such as a pseudo-terminal
    return s


def frame(command, payload=b""):
    out = bytearray([FEND, command])
    for b in payload:
        if b == FEND:
            out += bytes([FESC, TFEND])
        elif b == FESC:
            out += bytes([FESC, TFESC])
        else:
            out.append(b)
    out.append(FEND)
    return bytes(out)


def well_formed(command, payload):
    if command == ASK:
        return (len(payload) >= 1 and payload[0] in (STARTING, READY)
                and (len(payload) - 1) % MATERIAL_SIZE == 0
                and (len(payload) - 1) // MATERIAL_SIZE <= MAX_ENTRIES)
    if command == GIVE:
        return len(payload) == 1 + HASH_SIZE
    return False


class Reader:
    """Splits the board's output into log lines and answer frames. Log text
    is UTF-8, which never holds C0, so every C0 ends one frame and starts the
    next; bytes outside frames are log text."""

    def __init__(self):
        self.text = bytearray()
        self.frame = None
        self.escape = False
        self.bad = False

    def push(self, chunk):
        lines, frames = [], []
        for b in chunk:
            if b == FEND:
                if self.frame is not None and not self.bad and self.frame:
                    command, payload = self.frame[0], bytes(self.frame[1:])
                    if well_formed(command, payload):
                        frames.append((command, payload))
                    else:
                        self.text += self.frame   # log text between two frames
                elif self.frame:
                    self.text += self.frame
                self.frame, self.escape, self.bad = bytearray(), False, False
                continue
            if self.frame is None or self.bad:
                self.text.append(b)
                continue
            if not self.frame and not self.escape and b not in (ASK, GIVE):
                # Log text after a frame; the board's frames start C0 A0 or C0 A1.
                self.text.append(b)
                self.frame = None
                continue
            if self.escape:
                self.escape = False
                if b == TFEND:
                    self.frame.append(FEND)
                elif b == TFESC:
                    self.frame.append(FESC)
                else:
                    self.bad = True
            elif b == FESC:
                self.escape = True
            else:
                self.frame.append(b)
            if len(self.frame) > 2 + MAX_ENTRIES * MATERIAL_SIZE:
                self.text += self.frame
                self.frame = None
        while b"\n" in self.text:
            line, _, rest = bytes(self.text).partition(b"\n")
            self.text = bytearray(rest)
            lines.append(line.rstrip(b"\r").decode("utf-8", "replace"))
        return lines, frames


class Board:
    def __init__(self, device, log_path):
        self.device = device
        self.serial = open_port(device, 0.2)
        self.reader = Reader()
        self.frames = queue.Queue()
        self.log = open(log_path, "a", buffering=1) if log_path else None
        self.stamp_lines = []
        self.starting = 0
        self.running = True
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        while self.running:
            try:
                chunk = self.serial.read(4096)
            except (serial.SerialException, OSError):
                # The board restarted or was unplugged; wait for it to return.
                self.reopen()
                continue
            if not chunk:
                continue
            lines, frames = self.reader.push(chunk)
            for line in lines:
                if self.log:
                    self.log.write("%.3f %s\n" % (time.time(), line))
                if "[STAMP]" in line:
                    self.stamp_lines.append(line)
                    print("  board: " + line, flush=True)
            for f in frames:
                self.frames.put(f)

    def reopen(self):
        try:
            self.serial.close()
        except Exception:
            pass
        while self.running:
            time.sleep(0.5)
            try:
                self.serial = open_port(self.device, 0.2)
                print("  (port reopened)", flush=True)
                return
            except (serial.SerialException, OSError):
                pass

    def request(self, command, payload, seconds, match=lambda p: True):
        """The answer's payload, or None after seconds without one."""
        while not self.frames.empty():
            self.frames.get_nowait()   # answers nobody waits for any more
        try:
            self.serial.write(frame(command, payload))
        except (serial.SerialException, OSError):
            pass   # away; the caller asks again
        end = time.time() + seconds
        while time.time() < end:
            try:
                got_command, got = self.frames.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            if got_command == command and match(got):
                return got
        return None

    def ask(self, within=30):
        """The materials the board lists, or None if it never got ready."""
        end = time.time() + within
        while time.time() < end:
            payload = self.request(ASK, b"\x01", 1)
            if payload is None:
                continue
            if payload[0] == READY:
                return [payload[i:i + MATERIAL_SIZE] for i in range(1, len(payload), MATERIAL_SIZE)]
            self.starting += 1
            time.sleep(1)
        return None

    def give(self, material, stamp):
        hash_ = material[:HASH_SIZE]
        payload = self.request(GIVE, hash_ + stamp, 5, lambda p: p[1:] == hash_)
        return None if payload is None else payload[0]

    def close(self):
        self.running = False
        self.serial.close()


def worth_25(material, stamp):
    return int.from_bytes(hashlib.sha256(material + stamp).digest(), "big") <= WORTH_25


def search_part(material, start, stop, results):
    base = hashlib.sha256(material)
    n, tries = start, 0
    while not stop.is_set():
        for _ in range(50000):
            stamp = n.to_bytes(STAMP_SIZE, "big")
            h = base.copy()
            h.update(stamp)
            d = h.digest()
            tries += 1
            if d[0] == 0 and d[1] == 0 and d[2] == 0 and int.from_bytes(d, "big") <= WORTH_25:
                results.put((stamp, tries))
                return
            n = (n + 1) % (1 << (8 * STAMP_SIZE))
    results.put((None, tries))


def search(material, cores):
    """A stamp worth 25, the tries it took on all cores, and seconds."""
    started = time.time()
    stop = multiprocessing.Event()
    results = multiprocessing.Queue()
    parts = [multiprocessing.Process(target=search_part,
                                     args=(material, int.from_bytes(os.urandom(STAMP_SIZE), "big"), stop, results))
             for _ in range(cores)]
    for p in parts:
        p.start()
    stamp, tries = None, 0
    for _ in parts:
        found, n = results.get()
        tries += n
        if found and stamp is None:
            stamp = found
            stop.set()
    for p in parts:
        p.join()
    return stamp, tries, time.time() - started


def find_port(mac):
    for p in list_ports.comports():
        if (p.serial_number or "").upper() == mac.upper():
            return p.device
    return None


def bridge(device):
    """Bytes from stdin go to the port; bytes from the port go to stdout."""
    s = open_port(device, 0.05)

    def to_port():
        while True:
            data = os.read(0, 4096)
            if not data:
                os._exit(0)
            s.write(data)

    threading.Thread(target=to_port, daemon=True).start()
    while True:
        data = s.read(4096)
        if data:
            os.write(1, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    where = parser.add_mutually_exclusive_group(required=True)
    where.add_argument("--port", help="the board's serial port")
    where.add_argument("--mac", help="find the board's port by its USB serial number (an ESP32-S3's MAC)")
    what = parser.add_mutually_exclusive_group()
    what.add_argument("--ask", action="store_true", help="only ask what the board needs")
    what.add_argument("--wrong", action="store_true", help="give a stamp that isn't worth 25")
    what.add_argument("--unknown", action="store_true", help="give a stamp for a hash the board doesn't list")
    what.add_argument("--bridge", action="store_true", help="pass bytes between stdin/stdout and the port")
    what.add_argument("--follow", type=float, metavar="SECONDS", help="only log the board's output, for SECONDS")
    parser.add_argument("--within", type=float, default=30, help="seconds the board has to answer")
    parser.add_argument("--cores", type=int, default=os.cpu_count())
    parser.add_argument("--log", help="append the board's log lines here")
    args = parser.parse_args()

    device = args.port or find_port(args.mac)
    if not device:
        print(f"no port for {args.mac}", file=sys.stderr)
        return 2
    if args.bridge:
        bridge(device)
        return 0

    board = Board(device, args.log)
    try:
        if args.follow:
            time.sleep(args.follow)
            return 0
        needed = board.ask(args.within)
        if needed is None:
            if board.starting:
                print(f"the board answered \"starting\" {board.starting} times and never got ready")
            else:
                print("no answer from the board")
            return 1
        print(f"the board lists {len(needed)} announce(s) without a stamp: "
              + (", ".join(m[:HASH_SIZE].hex() for m in needed) or "none"))
        if args.ask:
            return 0

        if args.unknown:
            material = needed[0] if needed else bytes(MATERIAL_SIZE)
            hash_ = bytes(b ^ 0xFF for b in material[:HASH_SIZE])
            payload = board.request(GIVE, hash_ + bytes(STAMP_SIZE), 5, lambda p: p[1:] == hash_)
            answer = None if payload is None else payload[0]
            print(f"stamp for unlisted {hash_.hex()}: {ANSWERS.get(answer, answer)}")
            return 0 if answer == NOT_WAITING else 1

        if args.wrong:
            if not needed:
                print("FAIL: nothing listed to give a wrong stamp for")
                return 1
            material = needed[0]
            stamp = os.urandom(STAMP_SIZE)
            while worth_25(material, stamp):
                stamp = os.urandom(STAMP_SIZE)
            answer = board.give(material, stamp)
            print(f"wrong stamp for {material[:HASH_SIZE].hex()}: {ANSWERS.get(answer, answer)}")
            after = board.ask(5)
            still = after is not None and any(m[:HASH_SIZE] == material[:HASH_SIZE] for m in after)
            print("the board still lists it" if still else "FAIL: the board no longer lists it")
            return 0 if answer == NOT_WORTH and still else 1

        ok = True
        for material in needed:
            hash_ = material[:HASH_SIZE].hex()
            stamp, tries, seconds = search(material, args.cores)
            if not worth_25(material, stamp):
                print(f"FAIL: search for {hash_} returned a stamp not worth 25")
                return 1
            print(f"found {hash_}: {stamp.hex()} in {seconds:.1f} s, {tries:,} tries ({tries / seconds:,.0f}/s on {args.cores} cores)")
            answer = board.give(material, stamp)
            print(f"gave {hash_}: {ANSWERS.get(answer, answer)}")
            ok = ok and answer == ACCEPTED
        after = board.ask(5)
        if after is None:
            print("FAIL: no answer when asked again")
            return 1
        print(f"asked again: {len(after)} announce(s) without a stamp")
        return 0 if ok and not after else 1
    finally:
        time.sleep(1)   # the log lines that follow the last answer
        board.close()


if __name__ == "__main__":
    sys.exit(main())
