"""Writes stamp_vectors.json: byte-exact vectors for RETICULUM_BEHAVIOUR.md §10.

Every packet here is made by stock RNS 1.6.2, used as a library, and stock
RNS 1.6.2 decides whether it would take it with stamps enforced, as it does by
default. Only these are replaced while a vector is made: os.urandom (bytes
derived from the vector's label), time.time (a fixed second) and RNS's
storage paths (a temporary folder). Stamps are found by searching a fixed
sequence of candidates, so the file comes out the same every time.

--check checks the file against the rules of §10 using hashlib and the
cryptography package only, never RNS. The firmware's own tests read the JSON;
they never run this script.

    <a Python with rns==1.6.2> -I tests/vectors/make_stamp_vectors.py      # write the JSON
    <any Python with cryptography> -I tests/vectors/make_stamp_vectors.py --check

RNS is imported here to make the vectors and keeps its own licence. Nothing
of it is copied into this file, and nothing of this file goes into the
firmware.
"""

import argparse
import hashlib
import json
import math
import os
import sys
import tempfile
import time
import types

from cryptography.hazmat.primitives.asymmetric import ed25519, x25519
from cryptography.hazmat.primitives import serialization

HERE = os.path.dirname(os.path.abspath(__file__))
OUT_PATH = os.path.join(HERE, "stamp_vectors.json")

ROOT = b"RTNode stamp vectors v1"
T0 = 1790000000.0

ANNOUNCE_VALUE = 25.0     # what RTNode makes its announce stamps worth
ANNOUNCE_REQUIRED = 23.5  # what stock RNS 1.6.2 requires of an announce by default
PR_VALUE = 15.8           # what a path request stamp is made worth, and what stock requires
WEAK_VALUE = 10.0         # a stamp worth this much and less than PR_VALUE is refused
COSTS = [ANNOUNCE_VALUE, ANNOUNCE_REQUIRED, PR_VALUE]

MARKER = 0xC1             # the first byte of an extension
EXT_LEN = 16              # a path request extension: marker, flags, 14-byte stamp
ANNOUNCE_EXT_LEN = 18     # an announce extension: the same, then two link cost bytes
STAMP_LEN = 14

# Opaque stand-in for an interface discovery advert's app data: a flags byte,
# then bytes that end where its own 32-byte stamp would end. Stock RNS hands
# app data back to the discovery code without the announce extension, so what
# is in it does not matter here.
DISCOVERY_APP_DATA_LEN = 1 + 40 + 32


def fixed(label, n=32):
    """n bytes derived from a label: SHA-256 of ROOT/label/counter, chained."""
    out = b""
    i = 0
    while len(out) < n:
        out += hashlib.sha256(ROOT + b"/" + label.encode() + b"/" + str(i).encode()).digest()
        i += 1
    return out[:n]


def x25519_key(label):
    """A fixed X25519 private key, clamped as every key RNS generates is."""
    k = bytearray(fixed(label))
    k[0] &= 248
    k[31] &= 127
    k[31] |= 64
    return bytes(k)


def sha256(b):
    return hashlib.sha256(b).digest()


def trunc(b):
    return sha256(b)[:16]


def x_pub(prv):
    return x25519.X25519PrivateKey.from_private_bytes(prv).public_key().public_bytes(
        serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def ed_pub(seed):
    return ed25519.Ed25519PrivateKey.from_private_bytes(seed).public_key().public_bytes(
        serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def name_hash(*names):
    return sha256(".".join(names).encode())[:10]


# --------------------------------------------------------------------------
# §10.1 as written: fixed-point costs and targets
# --------------------------------------------------------------------------

def iroot(n, k):
    """The largest m with m**k <= n."""
    lo, hi = 1, 1 << (n.bit_length() // k + 1)
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if mid ** k <= n:
            lo = mid
        else:
            hi = mid - 1
    return lo


def cost_fp(cost):
    return max(0, min(math.floor(cost * 256 + 0.5), 100 * 256))


def target(cost):
    i, f = divmod(65536 - cost_fp(cost), 256)
    return (iroot(1 << (33 * 256 + f), 256) << i) >> 33


def worth(product, cost):
    return int.from_bytes(product, "big") <= target(cost)


# --------------------------------------------------------------------------
# Making the vectors with stock RNS 1.6.2
# --------------------------------------------------------------------------

def search_stamp(material, label, cost, below=None):
    """The first stamp of a fixed sequence worth `cost` over `material`
    (and, with `below`, not worth that much)."""
    prefix = fixed(label + "/prefix", 6)
    base = hashlib.sha256(material + prefix)
    limit = target(cost)
    floor = target(below) if below is not None else -1
    i = 0
    while True:
        h = base.copy()
        h.update(i.to_bytes(8, "big"))
        v = int.from_bytes(h.digest(), "big")
        if floor < v <= limit:
            return prefix + i.to_bytes(8, "big"), i + 1
        i += 1


def build():
    try:
        import RNS
        from RNS import Stamps
        from RNS._version import __version__ as rns_version
    except ImportError:
        sys.stderr.write("RNS is not importable: run with a Python that has rns==1.6.2\n")
        sys.exit(2)
    if rns_version != "1.6.2":
        sys.stderr.write(f"RNS {rns_version} is importable; these vectors are made with RNS 1.6.2\n")
        sys.exit(2)

    work = tempfile.mkdtemp(prefix="rtnode-stamp-vectors-")
    RNS.loglevel = RNS.LOG_ERROR
    state = {"label": None, "count": 0, "now": T0}

    def urandom(n):
        if state["label"] is None:
            raise AssertionError(f"RNS drew {n} random bytes outside a vector step")
        b = fixed(f"{state['label']}/urandom/{state['count']}", n)
        state["count"] += 1
        return b

    os.urandom = urandom
    time.time = lambda: state["now"]
    for sub in ("storage", "cache", "resources"):
        os.makedirs(os.path.join(work, sub))
    RNS.Reticulum.storagepath = os.path.join(work, "storage")
    RNS.Reticulum.cachepath = os.path.join(work, "cache")
    RNS.Reticulum.resourcepath = os.path.join(work, "resources")
    RNS.Transport.owner = types.SimpleNamespace(is_connected_to_shared_instance=False)
    RNS.Reticulum._Reticulum__transport_enabled = False
    stub = types.SimpleNamespace(
        get_first_hop_timeout=lambda h: RNS.Reticulum.DEFAULT_PER_HOP_TIMEOUT,
        is_blackholed=lambda h: False,
        get_packet_rssi=lambda h: None, get_packet_snr=lambda h: None, get_packet_q=lambda h: None,
        shared_instance_interface=None,
        _used_destination_data=lambda h: None,
    )
    RNS.Reticulum.get_instance = staticmethod(lambda: stub)
    RNS.Transport.cache = staticmethod(lambda *a, **k: None)
    RNS.Transport.STAMPS_ENABLED = True
    RNS.Transport.STAMPS_ENFORCED = True
    RNS.Transport.STAMP_DESTINATIONS = True
    assert RNS.Transport.DESTINATION_COST == ANNOUNCE_REQUIRED
    assert RNS.Transport.DESTINATION_VALUE == ANNOUNCE_VALUE
    assert RNS.Transport.PR_COST == PR_VALUE and RNS.Transport.PR_VALUE == PR_VALUE
    assert RNS.Identity.EXTPAYLOADMARKER == MARKER and RNS.Identity.STAMPLENGTH == STAMP_LEN
    assert RNS.Transport.PR_STAMPED_LENGTH == 48 + EXT_LEN

    v = {}

    # §10.1 the targets, confirmed against stock RNS's own functions
    v["stamp_targets"] = {"pins": "10.1 worth", "examples": []}
    for c in COSTS:
        fp = Stamps.cost_to_fp(c)
        assert fp == cost_fp(c)
        assert Stamps.target_from_cost(c) == target(c)
        v["stamp_targets"]["examples"].append({
            "cost": c, "fixed_point": fp, "target": format(target(c), "064x"),
        })

    node = RNS.Identity.from_bytes(x25519_key("rtnode/x25519") + fixed("rtnode/ed25519"))
    node_id = node.hash

    # §10.2 path requests, as stock RNS 1.6.2's path request check takes or drops them
    def stock_takes_path_request(data):
        """Stock's own parse and stamp check, in the order its inbound path request check runs them."""
        if len(data) not in (RNS.Transport.PR_STAMPED_LENGTH, RNS.Transport.PR_LENGTH, RNS.Transport.PR_LEGACY_LENGTH):
            return False
        pr = RNS.Transport.parse_path_request(data)
        if pr is None:
            return False
        ext = pr[3]
        if ext is None or ext[0] != RNS.Identity.EXTPAYLOADMARKER:
            return False
        return RNS.Transport.validate_pr_stamp(ext[RNS.Transport.PR_EXT_HEADERLENGTH:], pr[0], pr[2],
                                               required_value=RNS.Transport.PR_COST)

    pr_dst = RNS.Destination(None, RNS.Destination.OUT, RNS.Destination.PLAIN, "rnstransport", "path", "request")
    assert pr_dst.hash == trunc(name_hash("rnstransport", "path", "request"))

    def pr_packet(data):
        p = RNS.Packet(pr_dst, data, packet_type=RNS.Packet.DATA, transport_type=RNS.Transport.BROADCAST,
                       header_type=RNS.Packet.HEADER_1)
        p.pack()
        return p.raw

    dest = fixed("path-request/destination", 16)
    tag = fixed("path-request/tag", 16)
    other_tag = fixed("path-request/other-tag", 16)
    relay_id = fixed("path-request/relay-id", 16)
    material = RNS.Transport.pr_stamp_material(dest, tag)
    assert material == dest + tag
    stamp, tries = search_stamp(material, "path-request/stamp", PR_VALUE)
    assert RNS.Transport.validate_pr_stamp(stamp, dest, tag)
    weak, _ = search_stamp(material, "path-request/weak", WEAK_VALUE, below=PR_VALUE)
    assert Stamps.stamp_valid(weak, WEAK_VALUE, material) and not RNS.Transport.validate_pr_stamp(weak, dest, tag)
    ext = bytes([MARKER, 0x00]) + stamp

    pr_cases = (
        ("stamped", dest + node_id + tag + ext, True,
         "RTNode's own request, or one it stamped for a device"),
        ("relayed", dest + relay_id + tag + ext, True,
         "the same stamp sent on by another node: the transport id is not stamped"),
        ("unstamped", dest + node_id + tag, False,
         "a request without an extension, as RTNode sends today"),
        ("placeholder", dest + node_id + tag + bytes([MARKER, 0xFF]) + bytes(STAMP_LEN), False,
         "the marker that stock 1.6.2 puts on an unstamped request it sends on"),
        ("weak", dest + node_id + tag + bytes([MARKER, 0x00]) + weak, False,
         f"a stamp worth {WEAK_VALUE} but not {PR_VALUE}"),
        ("other-tag", dest + node_id + other_tag + ext, False,
         "the stamp moved to another tag: the tag is stamped"),
    )
    requests = []
    for label, data, takes, why in pr_cases:
        assert stock_takes_path_request(data) is takes, f"{label}: stock RNS 1.6.2 decided otherwise"
        requests.append({"case": label, "why": why, "data": data.hex(), "raw": pr_packet(data).hex(),
                         "stock_1_6_2_takes_it": takes})
    v["path_request_stamp"] = {
        "pins": "10.2 path requests",
        "path_request_destination": pr_dst.hash.hex(),
        "destination_hash": dest.hex(),
        "node_identity_hash": node_id.hex(),
        "tag": tag.hex(),
        "material": material.hex(),
        "stamp": stamp.hex(),
        "product": sha256(material + stamp).hex(),
        "made_worth": PR_VALUE,
        "candidates_tried": tries,
        "weak_stamp": weak.hex(),
        "weak_product": sha256(material + weak).hex(),
        "requests": requests,
    }

    # §10.3 RTNode's own announces, made by stock RNS with RTNode's identity
    discovery_app_data = bytes([0x00]) + fixed("discovery/app-data", DISCOVERY_APP_DATA_LEN - 1)
    destinations = (
        ("probe", ("rnstransport", "probe"), (
            ("announce", None, False),
            ("path-response", None, True),
        )),
        ("discovery", ("rnstransport", "discovery", "interface"), (
            ("announce", discovery_app_data, False),
        )),
    )
    out = []
    second = 0
    for dname, names, cases in destinations:
        d = RNS.Destination(node, RNS.Destination.IN, RNS.Destination.SINGLE, *names)
        assert d.name_hash == name_hash(*names)
        material = d.hash + node.get_public_key() + d.name_hash
        assert material == d.stamp_material()
        stamp, tries = search_stamp(material, f"announce/{dname}/stamp", ANNOUNCE_VALUE)
        value = Stamps.stamp_value(material, stamp)
        assert Stamps.stamp_valid(stamp, ANNOUNCE_VALUE, material)
        d.stamp, d.stamp_value = stamp, value
        d.set_link_cost(0)
        ext = bytes([MARKER, 0x00]) + stamp + bytes([0x00, 0x00])

        packets = []
        for label, app_data, path_response in cases:
            second += 1
            state.update(label=f"{dname}/{label}", count=0, now=T0 + second)
            packet = d.announce(app_data=app_data, path_response=path_response, send=False)
            state["label"] = None
            packet.pack()
            raw = packet.raw
            received = RNS.Packet(None, raw)
            assert received.unpack()
            RNS.Identity.known_destinations.pop(d.hash, None)
            assert RNS.Identity.validate_announce(received) is True, f"{dname}/{label}: stock RNS 1.6.2 refused it"
            assert RNS.Identity.recall_app_data(d.hash) == app_data
            packets.append({"case": label, "path_response": path_response, "raw": raw.hex(),
                            "app_data_given": app_data.hex() if app_data else "",
                            "stock_1_6_2_takes_it": True})

        # The same announce without a stamp, as RTNode sends today: dropped.
        second += 1
        RNS.Transport.STAMP_DESTINATIONS = False
        state.update(label=f"{dname}/unstamped", count=0, now=T0 + second)
        packet = d.announce(app_data=cases[0][1], send=False)
        state["label"] = None
        RNS.Transport.STAMP_DESTINATIONS = True
        packet.pack()
        received = RNS.Packet(None, packet.raw)
        assert received.unpack()
        RNS.Identity.known_destinations.pop(d.hash, None)
        assert not RNS.Identity.validate_announce(received), f"{dname}/unstamped: stock RNS 1.6.2 took it"
        packets.append({"case": "unstamped", "path_response": False, "raw": packet.raw.hex(),
                        "app_data_given": cases[0][1].hex() if cases[0][1] else "",
                        "stock_1_6_2_takes_it": False})

        out.append({
            "destination": ".".join(names),
            "destination_hash": d.hash.hex(),
            "name_hash": d.name_hash.hex(),
            "material": material.hex(),
            "stamp": stamp.hex(),
            "product": sha256(material + stamp).hex(),
            "candidates_tried": tries,
            "extension": ext.hex(),
            "packets": packets,
        })

    v["announce_stamp"] = {
        "pins": "10.3 RTNode's own announces",
        "private_key": node.get_private_key().hex(),
        "identity_hash": node_id.hex(),
        "made_worth": ANNOUNCE_VALUE,
        "required": ANNOUNCE_REQUIRED,
        "destinations": out,
    }
    return v


# --------------------------------------------------------------------------
# Checking the file against §10, without RNS
# --------------------------------------------------------------------------

def check(v):
    for e in v["stamp_targets"]["examples"]:
        assert cost_fp(e["cost"]) == e["fixed_point"], f"fixed point of {e['cost']}"
        assert format(target(e["cost"]), "064x") == e["target"], f"target of {e['cost']}"

    p = v["path_request_stamp"]
    dest, tag, stamp = (bytes.fromhex(p[k]) for k in ("destination_hash", "tag", "stamp"))
    node_id = bytes.fromhex(p["node_identity_hash"])
    assert p["path_request_destination"] == trunc(name_hash("rnstransport", "path", "request")).hex()
    material = dest + tag
    assert material.hex() == p["material"], "material is destination hash, then tag"
    assert len(stamp) == STAMP_LEN and sha256(material + stamp).hex() == p["product"]
    assert worth(sha256(material + stamp), p["made_worth"]), "stamp worth"
    weak = bytes.fromhex(p["weak_stamp"])
    assert worth(sha256(material + weak), WEAK_VALUE) and not worth(sha256(material + weak), PR_VALUE)

    def takes(data):
        """§10.2 as written: what stock 1.6.2 takes with stamps enforced."""
        if len(data) != 48 + EXT_LEN or data[48] != MARKER:
            return False
        return worth(sha256(data[:16] + data[32:48] + data[50:64]), PR_VALUE)

    for r in p["requests"]:
        data, raw = bytes.fromhex(r["data"]), bytes.fromhex(r["raw"])
        assert takes(data) is r["stock_1_6_2_takes_it"], r["case"]
        assert raw[0] == 0x08 and raw[1] == 0x00, "header 1, broadcast, data, to a plain destination"
        assert raw[2:18].hex() == p["path_request_destination"] and raw[18] == 0x00 and raw[19:] == data
    stamped = bytes.fromhex(p["requests"][0]["data"])
    assert stamped == dest + node_id + tag + bytes([MARKER, 0x00]) + stamp

    a = v["announce_stamp"]
    prv = bytes.fromhex(a["private_key"])
    pub = x_pub(prv[:32]) + ed_pub(prv[32:])
    assert trunc(pub).hex() == a["identity_hash"] == p["node_identity_hash"], "the same identity throughout"
    for d in a["destinations"]:
        nh = name_hash(*d["destination"].split("."))
        dest = trunc(nh + trunc(pub))
        assert nh.hex() == d["name_hash"] and dest.hex() == d["destination_hash"]
        material = dest + pub + nh
        assert material.hex() == d["material"], "material is destination hash, public key, name hash"
        stamp = bytes.fromhex(d["stamp"])
        assert len(stamp) == STAMP_LEN and sha256(material + stamp).hex() == d["product"]
        assert worth(sha256(material + stamp), a["made_worth"]) and worth(sha256(material + stamp), a["required"])
        ext = bytes.fromhex(d["extension"])
        assert ext == bytes([MARKER, 0x00]) + stamp + bytes([0x00, 0x00]), "no link cost asked"
        for pk in d["packets"]:
            raw = bytes.fromhex(pk["raw"])
            assert raw[0] & 0x03 == 1 and (raw[0] >> 2) & 0x03 == 0 and raw[0] & 0x40 == 0
            assert raw[0] & 0x20 == 0, "no ratchet"
            assert raw[2:18] == dest
            assert raw[18] == (0x0B if pk["path_response"] else 0x00), "context"
            data = raw[19:]
            assert data[:64] == pub and data[64:74] == nh
            random_hash, signature, app_data = data[74:84], data[84:148], data[148:]
            if pk["stock_1_6_2_takes_it"]:
                assert app_data[-ANNOUNCE_EXT_LEN:] == ext, "the extension ends the app data"
                assert app_data[:-ANNOUNCE_EXT_LEN].hex() == pk["app_data_given"]
            else:
                assert app_data.hex() == pk["app_data_given"], "unstamped: the app data alone"
            ed25519.Ed25519PublicKey.from_public_bytes(pub[32:]).verify(
                signature, dest + pub + nh + random_hash + app_data)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--check", action="store_true", help="check the JSON on disk against §10; exit 1 if a rule fails")
    args = ap.parse_args()
    if args.check:
        with open(OUT_PATH) as f:
            v = json.load(f)
        try:
            check(v)
        except AssertionError as e:
            print(f"stamp vectors: a rule fails: {e}")
            sys.exit(1)
        print("stamp vectors: every rule holds")
        return
    v = build()
    check(v)
    with open(OUT_PATH, "w") as f:
        f.write(json.dumps(v, indent=1) + "\n")
    print(f"wrote {OUT_PATH}")


if __name__ == "__main__":
    main()
