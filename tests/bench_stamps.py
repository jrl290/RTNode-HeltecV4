#!/usr/bin/env python3
"""RTNode against stock Reticulum 1.6.2, which drops what carries no stamp
(RETICULUM_BEHAVIOUR.md §10).

An uplink rnsd on stock 1.6.2 runs on this computer. RTNode's bench build
dials the uplink port as its backbone; a tap listens there and passes the
traffic on to the uplink's TCP server, one port up, noting each path request
and announce RTNode sends. Until a 1.6.2 program on the uplink has announced
two destinations, so that only the uplink knows them, the tap closes each
connection RTNode opens. Then:

  path-old    a client on an older Reticulum behind RTNode (its local TCP
              server) asks for a path to the first. RTNode sends the
              unstamped request on unstamped (it does no proof of work for
              devices), so the uplink drops it and the client gets no path.
              Passes when the client gets none and the tap saw RTNode send
              the request with 48 bytes of data.
  path-new    a 1.6.2 client behind RTNode finds a path to the second.
              Passes when it does and the tap saw the request go on with 64
              bytes, the extension starting C1 00.
  probe       rnprobe through a 1.6.2 rnsd on RTNode's local TCP server gets
              replies. rnprobe asks for the path first, so the rnsd must take
              RTNode's path response, which carries a stamp once RTNode has
              found one (about 15 minutes on a fresh board). Tried every 30 s
              until --probe-wait runs out.
  advert      with --advert (the bench_advert build): RTNode is restarted
              through its log port, and the uplink, with interface discovery
              on, lists the advert RTNode sends a minute after boot.

The uplink can't take the probe from the backbone side: RTNode's firewall
drops a backbone path request for any destination that isn't whitelisted,
its own probe included, and RTNode announces the probe at boot, before the
backbone connects.

The tap's notes, the uplink's path request and filter statistics and its log
are kept in the work folder.

    tests/bench_stamps.py --node 192.168.2.135 \\
        --rns162 <python with rns 1.6.2> --rns-old ../.venv/bin/python

Never point it at ~/.reticulum: every instance here gets its own config
folder and ports.
"""
import argparse
import json
import os
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

SHARED_PORT = 37528
CONTROL_PORT = 37529
LAN_SHARED_PORT = 37530
LAN_CONTROL_PORT = 37531

VECTORS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "vectors", "stamp_vectors.json")
# The plain destination rnstransport.path.request.
with open(VECTORS) as f:
    PATH_REQUEST_DESTINATION = bytes.fromhex(json.load(f)["path_request_stamp"]["path_request_destination"])


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def uplink_config(directory, port, discovery):
    write(os.path.join(directory, "config"),
          "[reticulum]\n"
          "  enable_transport = yes\n"
          "  share_instance = yes\n"
          f"  shared_instance_port = {SHARED_PORT}\n"
          f"  instance_control_port = {CONTROL_PORT}\n"
          f"  discover_interfaces = {'yes' if discovery else 'no'}\n"
          "[logging]\n"
          "  loglevel = 6\n"
          "[interfaces]\n"
          "  [[RTNode uplink]]\n"
          "    type = TCPServerInterface\n"
          "    enabled = yes\n"
          "    listen_ip = 127.0.0.1\n"
          f"    listen_port = {port}\n")


def lan_rnsd_config(directory, host, port):
    write(os.path.join(directory, "config"),
          "[reticulum]\n"
          "  enable_transport = no\n"
          "  share_instance = yes\n"
          f"  shared_instance_port = {LAN_SHARED_PORT}\n"
          f"  instance_control_port = {LAN_CONTROL_PORT}\n"
          "[logging]\n"
          "  loglevel = 4\n"
          "[interfaces]\n"
          "  [[RTNode local TCP]]\n"
          "    type = TCPClientInterface\n"
          "    enabled = yes\n"
          f"    target_host = {host}\n"
          f"    target_port = {port}\n")


def client_config(directory, host, port):
    write(os.path.join(directory, "config"),
          "[reticulum]\n"
          "  enable_transport = no\n"
          "  share_instance = no\n"
          "[logging]\n"
          "  loglevel = 4\n"
          "[interfaces]\n"
          "  [[RTNode local TCP]]\n"
          "    type = TCPClientInterface\n"
          "    enabled = yes\n"
          f"    target_host = {host}\n"
          f"    target_port = {port}\n")


# Runs on the uplink's shared instance and stays until killed. Stock 1.6.2
# makes the announce's stamp (worth 25) on one core on macOS, about 6 minutes
# here, so each destination gets a process of its own.
FAR = """
import sys, time, RNS
RNS.Reticulum(sys.argv[1])
destination = RNS.Destination(RNS.Identity(), RNS.Destination.IN, RNS.Destination.SINGLE,
                              "rtnodebench", "stamps", sys.argv[2])
print("FAR", sys.argv[2], destination.hash.hex(), flush=True)
destination.announce()
while True:
    time.sleep(1)
"""

# Asks for a path through RTNode and reports how long it took.
CLIENT = """
import sys, time, RNS
RNS.Reticulum(sys.argv[1])
time.sleep(4)  # the TCP connection
wanted = bytes.fromhex(sys.argv[2])
started = time.time()
RNS.Transport.request_path(wanted)
while not RNS.Transport.has_path(wanted) and time.time() - started < float(sys.argv[3]):
    time.sleep(0.05)
if RNS.Transport.has_path(wanted):
    print("RESULT found %.2f %d %s" % (time.time() - started, RNS.Transport.hops_to(wanted), RNS.__version__), flush=True)
else:
    print("RESULT none %.2f 0 %s" % (time.time() - started, RNS.__version__), flush=True)
"""


class NodeLog(threading.Thread):
    """Keeps the bench build's mirrored log (TCP 4243) in a file. Each new
    connection gets the last 16 KB again; every line starts with the seconds
    since boot, so a line seen before is a replay and is skipped. The node
    writes a heap line every 30 s, so 90 s of silence means the connection
    died with a restart."""

    def __init__(self, host, path):
        super().__init__(daemon=True)
        self.host, self.path = host, path
        self.lines = []
        self.seen = set()
        self.lock = threading.Lock()

    def run(self):
        with open(self.path, "a") as out:
            while True:
                try:
                    with socket.create_connection((self.host, 4243), timeout=10) as s:
                        s.settimeout(90)
                        buffer = b""
                        while True:
                            data = s.recv(4096)
                            if not data:
                                break
                            buffer += data
                            *complete, buffer = buffer.split(b"\n")
                            for raw in complete:
                                line = raw.decode("utf-8", "replace").rstrip("\r")
                                if line in self.seen:
                                    continue
                                self.seen.add(line)
                                stamp = time.strftime("%H:%M:%S")
                                out.write(f"{stamp} {line}\n")
                                out.flush()
                                with self.lock:
                                    self.lines.append(line)
                except OSError:
                    time.sleep(2)

    def find(self, pattern):
        with self.lock:
            return [line for line in self.lines if re.search(pattern, line)]


class Tap(threading.Thread):
    """Listens on the port RTNode dials and passes each connection on to the
    uplink. Both sides frame TCP with HDLC; the tap reads RTNode's frames and
    notes its path requests and announces. Until opened, it closes every
    connection at once; RTNode tries again 30 s after a connection that
    opened (TcpInterface.h)."""

    def __init__(self, port, uplink_port, log_path):
        super().__init__(daemon=True)
        self.port, self.uplink_port = port, uplink_port
        self.log = open(log_path, "a")
        self.lock = threading.Lock()
        self.opened = threading.Event()
        self.connections = 0
        self.requests = []   # (requested destination hex, data bytes, bytes 48-49 hex)
        self.announces = []  # (destination hex, ends with a C1 00 extension)

    def note(self, text):
        with self.lock:
            self.log.write(f"{time.strftime('%H:%M:%S')} {text}\n")
            self.log.flush()

    def run(self):
        server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        server.bind(("0.0.0.0", self.port))
        server.listen(4)
        while True:
            node, address = server.accept()
            if not self.opened.is_set():
                node.close()
                self.note(f"closed a connection from {address[0]}: the uplink is not ready")
                continue
            try:
                uplink = socket.create_connection(("127.0.0.1", self.uplink_port))
            except OSError as e:
                node.close()
                self.note(f"could not reach the uplink: {e}")
                continue
            with self.lock:
                self.connections += 1
            self.note(f"RTNode connected from {address[0]}:{address[1]}")
            threading.Thread(target=self.pump, args=(node, uplink, True), daemon=True).start()
            threading.Thread(target=self.pump, args=(uplink, node, False), daemon=True).start()

    def pump(self, source, sink, from_node):
        frame, escaped = None, False
        try:
            while True:
                data = source.recv(4096)
                if not data:
                    break
                sink.sendall(data)
                if not from_node:
                    continue
                for byte in data:
                    if byte == 0x7E:
                        if frame:
                            self.packet(bytes(frame))
                        frame, escaped = bytearray(), False
                    elif frame is None:
                        continue
                    elif byte == 0x7D:
                        escaped = True
                    else:
                        frame.append(byte ^ 0x20 if escaped else byte)
                        escaped = False
        except OSError:
            pass
        finally:
            for s in (source, sink):
                try:
                    s.close()
                except OSError:
                    pass
            if from_node:
                self.note("RTNode's connection closed")

    def packet(self, raw):
        # Flags, hops, [transport id], destination, context, data. The bench
        # uses no interface access codes (flag 0x80).
        if len(raw) < 19 or raw[0] & 0x80:
            return
        header_2 = (raw[0] >> 6) & 1
        packet_type = raw[0] & 0x03
        destination = raw[18:34] if header_2 else raw[2:18]
        data = raw[35:] if header_2 else raw[19:]
        if packet_type == 0 and destination == PATH_REQUEST_DESTINATION:
            marker = data[48:50].hex() if len(data) >= 50 else "none"
            with self.lock:
                self.requests.append((data[:16].hex(), len(data), marker))
            self.note(f"path request for {data[:16].hex()}: {len(data)} bytes of data, bytes 48-49 {marker}")
        elif packet_type == 1:
            stamped = len(data) >= 18 and data[-18] == 0xC1 and data[-17] == 0x00
            with self.lock:
                self.announces.append((destination.hex(), stamped))
            self.note(f"announce for {destination.hex()}, {'with' if stamped else 'without'} a C1 00 extension")

    def requests_for(self, destination):
        with self.lock:
            return [r for r in self.requests if r[0] == destination]


def rns_tool(python, tool, *args, timeout=60):
    """Runs an RNS program from the given venv as a black box."""
    exe = os.path.join(os.path.dirname(python), tool)
    try:
        done = subprocess.run([exe, *args], capture_output=True, text=True, timeout=timeout)
        return done.stdout + done.stderr
    except subprocess.TimeoutExpired as e:
        return (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or "") + "\n(timed out)"


def uplink_knows(python, uplink, destination):
    return destination in rns_tool(python, "rnpath", "--config", uplink, "-t")


def wait_for(what, check, seconds, every=2):
    started = time.time()
    while time.time() - started < seconds:
        if check():
            return time.time() - started
        time.sleep(every)
    print(f"  gave up waiting for {what} after {seconds} s")
    return None


def find_path(python, config, destination, wait):
    done = subprocess.run([python, "-c", CLIENT, config, destination, str(wait)],
                          capture_output=True, text=True, timeout=wait + 60)
    results = [line.split()[1:] for line in done.stdout.splitlines() if line.startswith("RESULT ")]
    words = results[-1] if results else ["none", "0", "0", "?"]
    return words[0] == "found", float(words[1]), int(words[2]), words[3]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--node", required=True, help="RTNode's address (its local TCP server)")
    parser.add_argument("--node-port", type=int, default=4242)
    parser.add_argument("--uplink-port", type=int, default=4290, help="the backbone port RTNode's bench build dials")
    parser.add_argument("--rns162", required=True, help="python of a venv with stock rns 1.6.2")
    parser.add_argument("--rns-old", required=True, help="python of a venv with an older rns")
    parser.add_argument("--probe", help="RTNode's rnstransport.probe hash; read from the node log if left out")
    parser.add_argument("--probe-wait", type=int, default=1500, help="seconds to keep trying rnprobe, and to wait for the advert")
    parser.add_argument("--advert", action="store_true", help="also check the discovery advert (bench_advert build)")
    parser.add_argument("--work", help="folder for configs and logs (default: a new temporary one)")
    args = parser.parse_args()

    work = args.work or tempfile.mkdtemp(prefix="rtnode-stamps-")
    print(f"work folder: {work}")
    uplink = os.path.join(work, "uplink")
    lan = os.path.join(work, "lan-rnsd")
    uplink_config(uplink, args.uplink_port + 1, args.advert)
    lan_rnsd_config(lan, args.node, args.node_port)
    client_config(os.path.join(work, "client-old"), args.node, args.node_port)
    client_config(os.path.join(work, "client-new"), args.node, args.node_port)

    node_log = NodeLog(args.node, os.path.join(work, "node.log"))
    node_log.start()
    tap = Tap(args.uplink_port, args.uplink_port + 1, os.path.join(work, "tap.log"))
    tap.start()

    results = {}
    processes = []
    try:
        rnsd = os.path.join(os.path.dirname(args.rns162), "rnsd")
        for config, log in ((uplink, "uplink.log"), (lan, "lan-rnsd.log")):
            processes.append(subprocess.Popen([rnsd, "--config", config], stdout=open(os.path.join(work, log), "w"),
                                              stderr=subprocess.STDOUT))
        time.sleep(6)
        print(rns_tool(args.rns162, "rnstatus", "--config", uplink).strip().splitlines()[-2])

        # Their logs go to files: a pipe nobody reads would fill and stop them.
        hashes = {}
        far_logs = {}
        for aspect in ("old", "new"):
            far_logs[aspect] = os.path.join(work, f"far-{aspect}.log")
            processes.append(subprocess.Popen([args.rns162, "-c", FAR, uplink, aspect],
                                              stdout=open(far_logs[aspect], "w"), stderr=subprocess.STDOUT))

        def named():
            for aspect, path in far_logs.items():
                with open(path) as far_log:
                    for line in far_log:
                        if line.startswith("FAR "):
                            hashes[aspect] = line.split()[2]
            return len(hashes) == 2
        if wait_for("the far programs to start", named, 60, every=1) is None:
            return 1
        print(f"far destinations: old {hashes['old']}, new {hashes['new']}")
        known = wait_for("the uplink to know both", lambda: all(uplink_knows(args.rns162, uplink, h) for h in hashes.values()), 1500, every=10)
        if known is None:
            return 1
        print(f"the uplink knows both after {known:.0f} s")
        # The uplink's own rebroadcasts of them are over well before this.
        time.sleep(20)
        tap.opened.set()
        # RTNode has been failing to connect while the tap was closed, and its
        # reconnect waits double up to 600 s (TcpInterface.h).
        connected = wait_for("RTNode to connect to the uplink", lambda: tap.connections > 0, 660, every=1)
        if connected is None:
            return 1
        print(f"RTNode connected after {connected:.0f} s")
        time.sleep(5)

        for case, python in (("old", args.rns_old), ("new", args.rns162)):
            found, seconds, hops, version = find_path(python, os.path.join(work, f"client-{case}"), hashes[case], 30)
            print(f"path-{case}: client on RNS {version} {'found' if found else 'did NOT find'} the path to "
                  f"{hashes[case]} in {seconds:.2f} s{f', {hops} hops' if found else ''}")
            short = hashes[case][:8]
            sent = tap.requests_for(hashes[case])
            print("  tap: " + ("; ".join(f"RTNode sent it with {size} bytes of data, bytes 48-49 {marker}"
                                         for _, size, marker in sent) or "RTNode sent no request for it"))
            if case == "old":
                went_on = node_log.find(rf"forwarded path request for {short} came unstamped and goes on unstamped")
                print(f"  node log: {went_on[-1] if went_on else 'no line saying the request went on unstamped'}")
                results["path-old"] = not found and any(size == 48 for _, size, _ in sent)
            else:
                kept = node_log.find(rf"forwarded path request for {short} keeps the stamp")
                print(f"  node log: {kept[-1] if kept else 'no line saying the stamp was kept'}")
                results["path-new"] = found and any(size == 64 and marker == "c100" for _, size, marker in sent)
            time.sleep(3)

        probe = args.probe
        if not probe:
            seen = node_log.find(r"respond to probe requests on|setup page probe destination")
            for line in seen:
                m = re.search(r"([0-9a-f]{32})", line)
                if m:
                    probe = m.group(1)
        if not probe:
            print("probe: RTNode's probe hash is not in the node log yet; pass --probe")
            results["probe"] = False
        else:
            print(f"probe: rnprobe through the 1.6.2 rnsd on RTNode's local TCP server ({probe})")
            started, tries, out = time.time(), 0, ""
            results["probe"] = False
            while time.time() - started < args.probe_wait:
                tries += 1
                out = rns_tool(args.rns162, "rnprobe", "--config", lan, "-n", "3", "-t", "15",
                               "rnstransport.probe", probe, timeout=120)
                if re.search(r"[Vv]alid reply|[Rr]ound-trip", out):
                    results["probe"] = True
                    break
                time.sleep(30)
            print(f"  {'replies' if results['probe'] else 'no replies'} after {time.time() - started:.0f} s, {tries} tries")
            print("  " + "\n  ".join(line for line in out.strip().splitlines() if line.strip()))

        if args.advert:
            # RTNode sends its advert 60 s after boot and then every 6 hours
            # (Advertise.h), so restart it while the uplink is connected. A
            # second client on the log port replaces the first, and the log
            # reader reconnects at once, so the command goes with the connect.
            print("advert: restarting RTNode so that it advertises while connected")
            with socket.create_connection((args.node, 4243), timeout=10) as s:
                s.sendall(b"restart\n")
                time.sleep(1)

            # Stock 1.6.2 lists RTNode's advert only with --show-unknown: it
            # carries no software version.
            def listed():
                out = rns_tool(args.rns162, "rnstatus", "--config", uplink, "-d", "--show-unknown")
                return re.search(r"Available", out)
            took = wait_for("the discovery advert", listed, args.probe_wait, every=15)
            results["advert"] = took is not None
            if took is not None:
                print(f"  the uplink lists it {took:.0f} s after the restart")
            print(rns_tool(args.rns162, "rnstatus", "--config", uplink, "-d", "--show-unknown").strip())
            for line in node_log.find(r"read from flash"):
                print("  node: " + line)

        stats = rns_tool(args.rns162, "rnstatus", "--config", uplink, "-P", "-F", "-A")
        write(os.path.join(work, "uplink-stats.txt"), stats)
        print("uplink statistics: " + os.path.join(work, "uplink-stats.txt"))
        with tap.lock:
            announced = sorted(set(tap.announces))
        for destination, stamped in announced:
            print(f"  tap: RTNode announced {destination} {'with' if stamped else 'without'} a C1 00 extension")
        for line in node_log.find(r"\[STAMP\]"):
            print("  node: " + line)
    finally:
        for process in reversed(processes):
            process.send_signal(signal.SIGINT)
        time.sleep(2)
        for process in processes:
            if process.poll() is None:
                process.kill()

    print()
    for name, ok in results.items():
        print(f"{'PASS' if ok else 'FAIL'} {name}")
    return 0 if results and all(results.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
