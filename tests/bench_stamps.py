#!/usr/bin/env python3
"""RTNode against stock Reticulum 1.6.2, which drops what carries no stamp
(RETICULUM_BEHAVIOUR.md §10).

An uplink rnsd on stock 1.6.2 runs on this computer with a TCP server on the
port RTNode's bench build dials as its backbone. Before RTNode may connect, a
1.6.2 program on the uplink announces two destinations, so only the uplink
knows them. The uplink's TCP server is then attached and RTNode connects.
Then:

  path-old    a client on an older Reticulum behind RTNode (its local TCP
              server) asks for a path to the first. RTNode sends its
              unstamped request on unstamped (it does no proof of work for
              devices), so the uplink drops it and the client gets no path.
              Passes when the client gets none and the node log shows the
              request went on unstamped.
  path-new    a 1.6.2 client behind RTNode finds a path to the second:
              RTNode must send its request on with the client's stamp.
  probe       the uplink takes RTNode's probe announce, which carries a
              stamp once RTNode has found one (minutes on a fresh board),
              and rnprobe through the uplink gets replies.
  advert      with --advert (the bench_advert build): the uplink, with
              interface discovery on, lists RTNode's discovery advert.

The uplink's path request and filter statistics and its log are kept in
the work folder.

    tests/bench_stamps.py --node 192.168.2.135 \\
        --rns162 <python with rns 1.6.2> --rns-old ../.venv/bin/python

Never point it at ~/.reticulum: every instance here gets its own config
folder and ports.
"""
import argparse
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
          "    enabled = no\n"
          "    listen_ip = 0.0.0.0\n"
          f"    listen_port = {port}\n")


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
    """Keeps the bench build's mirrored log (TCP 4243) in a file."""

    def __init__(self, host, path):
        super().__init__(daemon=True)
        self.host, self.path = host, path
        self.lines = []
        self.lock = threading.Lock()

    def run(self):
        with open(self.path, "a") as out:
            while True:
                try:
                    with socket.create_connection((self.host, 4243), timeout=10) as s:
                        s.settimeout(None)
                        buffer = b""
                        while True:
                            data = s.recv(4096)
                            if not data:
                                break
                            buffer += data
                            *complete, buffer = buffer.split(b"\n")
                            for raw in complete:
                                line = raw.decode("utf-8", "replace").rstrip("\r")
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
    parser.add_argument("--probe-wait", type=int, default=1500, help="seconds to wait for the uplink to take the probe announce")
    parser.add_argument("--advert", action="store_true", help="also check the discovery advert (bench_advert build)")
    parser.add_argument("--work", help="folder for configs and logs (default: a new temporary one)")
    args = parser.parse_args()

    work = args.work or tempfile.mkdtemp(prefix="rtnode-stamps-")
    print(f"work folder: {work}")
    uplink = os.path.join(work, "uplink")
    uplink_config(uplink, args.uplink_port, args.advert)
    client_config(os.path.join(work, "client-old"), args.node, args.node_port)
    client_config(os.path.join(work, "client-new"), args.node, args.node_port)

    node_log = NodeLog(args.node, os.path.join(work, "node.log"))
    node_log.start()

    results = {}
    processes = []
    try:
        uplink_log = open(os.path.join(work, "uplink.log"), "w")
        rnsd = os.path.join(os.path.dirname(args.rns162), "rnsd")
        processes.append(subprocess.Popen([rnsd, "--config", uplink], stdout=uplink_log, stderr=subprocess.STDOUT))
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
        print(rns_tool(args.rns162, "rnstatus", "--config", uplink, "--attach", "RTNode uplink").strip())
        connected = wait_for("RTNode to connect to the uplink",
                             lambda: re.search(r"Clients\s*:\s*[1-9]", rns_tool(args.rns162, "rnstatus", "--config", uplink, "RTNode uplink")),
                             300)
        if connected is None:
            return 1
        print(f"RTNode connected after {connected:.0f} s")
        time.sleep(5)

        for case, python in (("old", args.rns_old), ("new", args.rns162)):
            found, seconds, hops, version = find_path(python, os.path.join(work, f"client-{case}"), hashes[case], 30)
            print(f"path-{case}: client on RNS {version} {'found' if found else 'did NOT find'} the path to "
                  f"{hashes[case]} in {seconds:.2f} s{f', {hops} hops' if found else ''}")
            short = hashes[case][:8]
            if case == "old":
                went_on = node_log.find(rf"forwarded path request for {short} came unstamped and goes on unstamped")
                print(f"  node log: {went_on[-1] if went_on else 'no line saying the request went on unstamped'}")
                results["path-old"] = not found and bool(went_on)
            else:
                kept = node_log.find(rf"forwarded path request for {short} keeps the stamp")
                print(f"  node log: {kept[-1] if kept else 'no line saying the stamp was kept'}")
                results["path-new"] = found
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
            print(f"probe: waiting for the uplink to take RTNode's probe announce ({probe})")
            took = wait_for("the probe announce", lambda: uplink_knows(args.rns162, uplink, probe), args.probe_wait, every=10)
            if took is None:
                results["probe"] = False
            else:
                print(f"  the uplink knows the probe after {took:.0f} s")
                out = rns_tool(args.rns162, "rnprobe", "--config", uplink, "-n", "3", "-t", "15",
                               "rnstransport.probe", probe, timeout=120)
                print("  " + "\n  ".join(line for line in out.strip().splitlines() if line.strip()))
                results["probe"] = bool(re.search(r"[Vv]alid reply|[Rr]ound-trip", out))

        if args.advert:
            def listed():
                return re.search(r"RTNode", rns_tool(args.rns162, "rnstatus", "--config", uplink, "-d"))
            took = wait_for("the discovery advert", listed, args.probe_wait, every=15)
            results["advert"] = took is not None
            print(rns_tool(args.rns162, "rnstatus", "--config", uplink, "-d").strip())

        stats = rns_tool(args.rns162, "rnstatus", "--config", uplink, "-P", "-F", "-A")
        write(os.path.join(work, "uplink-stats.txt"), stats)
        print("uplink statistics: " + os.path.join(work, "uplink-stats.txt"))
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
