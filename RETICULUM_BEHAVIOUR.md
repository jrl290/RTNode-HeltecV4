# Reticulum behaviour RTNode implements

RTNode is GPL-3, because it is built on the RNode firmware. The Python reference
implementation of Reticulum is under the Reticulum License, whose conditions the
GPL does not allow us to pass on. So nothing in RTNode is translated from the
Python code. Where RTNode needs to behave as a Reticulum node does, the behaviour
is described here, in our own words, and the code is written from these
descriptions.

The numbers below are either facts the network relies on (formats, constants
other nodes check) or parameters chosen so that RTNode behaves like other
Reticulum transport nodes. Sections name the code that implements them.

## 1. Ingress control: announces from a flooding source

*Code: `lib/microReticulum/src/AnnounceGate.h`; wired up in `Interface.cpp`,
`Transport.cpp` (inbound announces, `release_held_announces()`),
`TcpInterface.h` and `BleInterface.h`.*

A device that suddenly sends announces for many destinations the node has never
heard of, such as a new client replaying a big path table or a misbehaving app,
could keep an ESP32 busy checking signatures and fill its path table. Ingress
control holds such announces back and lets them in slowly once the flood is over.

**Sources.** Each interface is a source. A TCP server interface keeps a
separate source for each connected client slot, so that one flooding client does
not get every other client's announces held. A Bluetooth interface starts a new
source for each new peer. When a client or peer goes, its source, and
everything held for it, goes too.

**Arrivals.** Every announce that arrives from a source is recorded with its
arrival time. Only the 48 most recent arrivals are kept. An announce that is
being let back in after being held is not recorded again.

**Rate.** A source's announce rate is the number of recorded arrivals divided
by the seconds since the oldest of them. It counts as zero while there are two
or fewer arrivals, or while no time has passed since the oldest. Each time the
rate is measured, if the oldest arrival is more than 10 seconds old it is
forgotten afterwards. One is forgotten per measurement, so a quiet source's
rate drains away gradually.

**Flood threshold.** A source that is less than 2 hours old floods above
3 announces per second. An older source floods above 10 per second.

**Start of a flood.** When a source that is not flooding measures above its
threshold, it is flooding from then on. The first held announce may be let in
15 seconds later at the earliest. The node logs
`[INGRESS] <source> burst: <rate> announces/s > <threshold>, holding new destinations`.

**End of a flood.** While a source floods, every measurement at or above its
threshold counts as still flooding. The flood ends at the first measurement
that meets all three of these conditions:
- it is below the threshold;
- the source has not measured at or above the threshold for more than 15 seconds;
- the source still has at least two recorded arrivals.

The node then logs `[INGRESS] <source> burst over, <n> announces held`. A
measurement that ends a flood still counts as flooding for the announce that
caused it.

**Which announces are held.** An announce is held only when all of these are
true:
- it arrived on an interface and is not being let back in;
- its destination is not in the path table;
- no path request (the node's own, or one forwarded for someone else) is waiting for it;
- its source is flooding.

Re-announces of known destinations are not held. Announce rate limiting
handles those.

**Holding.** For each source, the node holds at most one announce per
destination. A newer announce for the same destination replaces the held one,
even when the store is full. An announce 127 or more hops away is never held.
A source holds at most 256 announces, and all sources together at most 512.
Boards without PSRAM allow 32 for each. An announce that cannot be held is
dropped and counted (the `ic_drop` telemetry), and the first drop is logged.
A held announce is kept exactly as it arrived, IFAC included, so it is checked
in full when it is let in.

**Letting held announces in.** Every 5 seconds, counted from the end of the
previous round, the node visits every source of every interface:
1. It measures the source's rate. This can forget an old arrival and can end
   a flood, as above.
2. If the source is not flooding, holds something, its next release time has
   come, and a second measurement is below its threshold, it takes out the
   held announce with the fewest hops. When several tie, the one held longest
   goes first. The source's next release is then 5 seconds later.

When the round is over, each announce taken out goes through inbound
processing as if it had just arrived on its interface. It is neither recorded
as an arrival nor held again.

## 2. Answering path requests the node forwarded

*Code: `Transport::path_request_handler()` and
`Transport::answer_forwarded_path_requests()` in `Transport.cpp`.*

When a device asks the node for a path it does not know, and the node passes
the request on to the rest of the network, it remembers who asked:
- the interface the request came in on;
- any later askers for the same destination, added to the same entry, each interface once;
- the entry lasts as long as a path request does (`PATH_REQUEST_TIMEOUT`);
- at most 64 destinations are remembered at once.

When an announce for that destination is accepted into the path table, every
remembered asker gets it at once as a path response, and the entry is
forgotten. The response is the announce's data, sent on the asker's interface
as a transport packet with this node as the transport, with the announce's hop
count and context flag kept.

The node does not also re-send every announce straight to its local clients.
RTNode treats all its LAN interfaces as local, LoRa included, and that would
double the airtime of every announce on LoRa.

## 3. Relay rules

*Code: `Transport::inbound()` in `Transport.cpp`.*

- **Proofs on an established link** are relayed only by link transport. A
  proof goes out on the side of the link opposite to the one it came in on,
  and nowhere else.
- **A packet with no transport header** names no next hop: its sender
  believes the destination is in range. If the node's path to that
  destination leads back out of the same interface, the two are in range of
  each other and the node does not relay the packet.
- **A packet addressed to a link this node does not carry** is not relayed,
  and the node does not ask the network for a path to it. A link is never
  announced, so no path request for one can be answered. On LoRa a node hears
  the links of other nodes in range all the time; asking for a path after each
  of their packets put about a second of path request on the air for every
  one of them.
- **A packet travelling a link back towards its initiator** is relayed only
  when its hop count equals exactly the hop count recorded for that direction
  of the link.
- **The duplicate filter.** An accepted packet normally goes into the filter
  of packets already seen as soon as it arrives. Two kinds do not:
  - a packet addressed to a link this node carries goes in only once link
    transport has decided that this node is the one to relay it;
  - a link request proof does not go in on arrival.

  On a shared medium such as LoRa the node can hear a copy of such a packet
  before the copy it is meant to relay. Filtering the early copy would make
  it drop the one that matters.

## 4. When a client goes

*Code: `Transport::forget_interface_routes()`, called by `BleInterface.h`.*

When a peer that had its own interface slot leaves, the node forgets every
path, link and reverse entry that goes through that slot, so nothing is sent
into a connection that no longer exists.

## 5. Interface discovery announces

*Code: `Advertise.h`.*

The announce format follows the description in the Reticulum manual
(https://reticulum.network/manual/interfaces.html). It is sent on the
`rnstransport.discovery.interface` destination, with app data made of a flags
byte, a msgpack map of numbered fields, and a proof-of-work stamp. These
values are what other nodes check:

| What | Value |
|---|---|
| Stamp value | 16. A node on Reticulum 1.5 ignores a value-14 stamp three times in four. |
| Workblock expansion rounds | 20 |
| Stamp size | 32 bytes |

These are RTNode's own choices, made to match other nodes:

| What | Value |
|---|---|
| Default interval | 6 hours |
| First announce | 1 minute after boot |
| IFAC network name and key | published only when the user turns that on (off by default) |

## 6. The link MTU in a relayed link request

*Code: `fit_link_request_mtu()` in `Transport.cpp`.*

A link request may end with the MTU its sender wants for the link, together
with the link mode (`LINK_MTU_SIZE` bytes). When the node relays such a
request, it makes sure the request asks for no more than this node can carry:
- If the interface the request goes out on has no hardware MTU, or can
  neither configure its MTU nor has a fixed one, the node removes the MTU
  from the request. The link then uses the default MTU.
- Otherwise the link can have at most the smallest of: the MTU asked for, the
  hardware MTU of the interface the request goes out on, and the hardware MTU
  of the interface it came in on, if that one has one. When that is less than
  what was asked, the node rewrites the request to ask for it, keeping the
  link mode.

Without this, two TCP devices linking through a node with a smaller buffer on
the way (a 1064-byte serial or LoRa frame) agree on an MTU the node cannot
carry, and transfers stall part way.

## 7. The announce cap on slow interfaces

*Code: `Transport::announce_cap_allows()` and
`Transport::process_announce_queues()` in `Transport.cpp`; the LoRa
interface's bitrate and cap in `RNode_Firmware.ino`.*

Relayed announces could take all of a slow interface's airtime. So on an
interface slower than 50 kbps (in practice LoRa) they are kept to a share of
it, 2% (`Type::Reticulum::ANNOUNCE_CAP`).

**What is capped.** Only relayed announces sent to every interface. An
announce this node makes (0 hops), one sent to a single interface (a path
response), and anything on an interface whose bitrate is unknown (0) or at
least 50 kbps go out at once.

**When one may go.** Each interface keeps the time its next capped announce
may go. An announce goes at once if nothing is queued and that time has
passed. Sending it moves the time on by its airtime (its size in bits over
the bitrate) divided by the cap: at 2%, fifty times its airtime.

**The queue.** Any other capped announce waits in the interface's queue,
which keeps one announce per destination. A newer announce for a queued
destination (newer by the emission time carried in the announce) takes the
old one's place, with its own hops and a fresh queue time; an older or equal
one is let go. The queue holds at most 64. When it is full, an announce for a
new destination is dropped.

**Sending from the queue.** On each pass of the transport jobs, for each
interface whose time has come:
1. it forgets queued announces more than 3 hours old
   (`QUEUED_ANNOUNCE_LIFE`), counted from their queue time;
2. it sends the queued announce with the fewest hops, the earliest queued
   when several tie;
3. it moves the interface's time on as above, or not at all when the bitrate
   or the cap is unknown.

**Path requests.** A path request the node passes on for a device on the
backbone is not sent on an interface where the cap is in force (announces
queued, or its time not yet come), and sending one moves the time on like an
announce. One passed on for a LAN-side device always goes out, and leaves the
cap alone: the firewall protects LAN-side devices from the backbone, never
from each other.

Under heap pressure the node empties every announce queue.

## 8. Proofs go first on LoRa

James, 2026-12-01 ("Confirmations first"). A proof (a packet's, a link's, a
resource's) goes on the air ahead of the data packets waiting in the radio's
queue, never ahead of a packet already on the air. Its sender is waiting on
it: one that waits behind data past the sender's wait makes the sender send
again, on a channel that is already full.

On the staging R8 and a T-Deck beside it, with the R8 relaying stock LXMF
senders from TCP, a proof for a packet the T-Deck sent waited 24 s in the
R8's queue behind three larger packets (a 491-byte packet takes about 4 s on
the air at SF10 and 125 kHz), past the T-Deck's wait; the copy went again
through RFed. Before the random wait was restored on the R8 the T-Deck's
own proofs waited a median of 61 s, and the senders gave up on messages the
T-Deck had taken.

Transport::transmit reads the packet type before IFAC masks the header and
hands a proof to the interface's `send_outgoing_first`; RTNode's LoRa
interface keeps up to four in slots of their own, which the radio takes from
first. A proof too long for a slot, or with every slot taken, goes in its turn.
An interface without a queue sends a proof as any other packet.

## 9. A channel activity check right before each send on LoRa

James, 2026-12-01 ("Yes, try it"). Before a packet goes on the air, once the
wait for the channel (DIFS and the random wait) has passed, the SX1262 runs
its channel activity detection (CAD) for a few symbol times, and the packet
goes only if it heard no LoRa transmission. If it heard one, the radio goes
back to listening and the queue waits for the channel again, with a new
random wait, and checks again before the next try.

Why: the wait's own check (medium_free) hears another radio's packet only
from its preamble. A radio that was sending, or had just turned back to
listening, when another packet began takes the channel as free for the rest
of that packet and sends over it. CAD hears LoRa symbols mid-packet too, and
only LoRa: unlike RNode firmware's interference avoidance (on by default
upstream, off in RTNode's node mode), it isn't stopped by other radio noise
on the band.

What it can't do: hear a transmission that starts in the same instant as its
own. Two radios that both draw the same slot of the random wait still
collide; the random wait is what makes that rare.

Thresholds: as recommended for 125 kHz in Semtech's CAD application note
(two symbols below SF9 and four from SF9, a detection peak rising with the
spreading factor, a minimum of 10). A check that gives no result within
500 ms counts as having heard something. Each check that hears a
transmission logs `[LoRa] TX BLOCKED: CAD heard a transmission under way`.
Other radios than the SX1262 send as before.

## 10. Stamps (Reticulum 1.6)

*Code: `lib/microReticulum/src/Stamps.h` (targets, extensions, the search) and
`StampWorker.cpp` (where searches run); `Transport::request_path()`,
`Transport::path_request_handler()`, `Transport::path_request()`,
`Transport::stamp_jobs()` and `Transport::stamp_announces()` in
`Transport.cpp`; the probe announce in `Transport::start()`;
`Destination::announce()`; `Advertise.h`. Vectors:
`tests/vectors/stamp_vectors.json`, made with stock Reticulum 1.6.2 by
`tests/vectors/make_stamp_vectors.py`, checked by
`tests/native/test_stamps.cpp`. Bench: `tests/bench_stamps.py`.*

James, 2026-12-06 ("Yes, start it"). From Reticulum 1.6.2, stock nodes ask
proof of work, a *stamp*, on announces and path requests, and with their
default settings they drop those that come without one. Their settings can
make the rule stricter but not switch it off. RTNode already passes stamps on
untouched: it relays and caches announces as the bytes it received, so their
stamps go with them, and it relays link requests byte for byte. What it lacks
is stamps on its own path requests, the stamps on the path requests it sends
on for others (it drops them today, because it rebuilds each request it sends
on), and stamps on its own announces. A 1.6.2 node drops all of these today.

### 10.1 What a stamp is worth

A stamp is 14 bytes, chosen freely. It is checked against some *material*,
which differs for announces and path requests (below). Take the SHA-256 of the
material followed by the stamp, and read the 32-byte result as one unsigned
big-endian number, the *product*. A stamp is worth a cost when its product is
no greater than that cost's target:

| Cost | Used for | Target (32 bytes, big-endian) |
|---|---|---|
| 25 | what RTNode makes its announce stamps worth | `0000008000000000000000000000000000000000000000000000000000000000` (2^231) |
| 23.5 | what a 1.6.2 node asks of an announce by default | `0000016a09e66780000000000000000000000000000000000000000000000000` |
| 15.8 | what a path request stamp is made worth, and what a 1.6.2 node asks | `000125e857118000000000000000000000000000000000000000000000000000` |

RTNode only makes stamps, so it needs the targets for 25 and 15.8 and nothing
else. For any other cost c: let p = floor(256·c + 0.5), held between 0 and
25600; write 65536 − p as 256·i + f with 0 ≤ f < 256; the target is
floor(r·2^i / 2^33), where r is the largest whole number whose 256th power is
at most 2^(8448+f). The vectors give the three targets above, and the script
computes them this way.

Making a stamp means trying candidates until one is worth the cost. On
average a cost of c takes about 2^c tries: about 57,000 for 15.8 and about
33.5 million for 25.

### 10.2 Path requests

A path request is a data packet, header type 1, broadcast, to the plain
destination `rnstransport.path.request`. Its data is the destination hash
(16 bytes), the identity hash of the node sending it (16), and a tag (16). A
stamped request adds a 16-byte *extension*: the byte `C1`, the byte `00`,
then the 14-byte stamp, for 64 bytes in all.

The stamp's material is the destination hash followed by the tag (32 bytes),
and it is made worth 15.8. The sender's identity hash is not stamped, so a
node that sends a request on, with its own identity hash in place of the
first sender's, keeps the stamp valid as long as it keeps the tag.

With its default settings a 1.6.2 node takes a request only if it is 64 bytes
long, byte 48 is `C1` and the stamp is worth 15.8 over destination hash and
tag. It drops a 48-byte request without an extension. When a 1.6.2 node sends
on a request that came to it without a stamp, it adds an extension of `C1`,
`FF` and 14 zero bytes, which other 1.6.2 nodes also drop.

RTNode:
- **Sends on a stamped request with its stamp.** A request it received
  counts as stamped when it is 64 bytes and bytes 48 and 49 are `C1 00`.
  When RTNode sends such a request on, it keeps the tag and puts the received
  extension after it, unchanged. It does not check the stamp's worth; a
  1.6.2 node further on does that.
- **Sends on an unstamped request unstamped.** A request that came without a
  stamp, from a device on LoRa, Bluetooth or the LAN or from a node on an
  older Reticulum, goes on as today: 48 bytes, with no extension. RTNode does
  no proof of work for other devices. James, 2026-12-06: "I don't think we can
  allow RTNode to stamp path requests for the devices behind it. RTNode is an
  ESP32. I doubt it has the processing power to run stamps for just anyone".
  A device must stamp its own requests to find paths through 1.6.2 nodes.
- **Stamps its own requests, one at a time.** Every request RTNode makes for
  itself gets a stamp worth 15.8 over the destination hash and its own new
  tag. One search runs at a time; the next request waits its turn.
- **Gives up after 15 seconds.** A search that has found no stamp in 15
  seconds stops, and the request goes on unstamped (48 bytes), as today.
  Stock nodes use the same bound.
- **Stamps a request once.** The same 64 bytes go out on every interface the
  request is sent on.
- **Checks nothing it receives.** RTNode takes and answers requests with or
  without a stamp, and keeps passing unstamped traffic from devices and older
  nodes, as today.

RTNode sends its own request only once its stamp is found (or the search
gives up), because a 1.6.2 node that has dropped an unstamped request also
drops the stamped one with the same tag as a duplicate.

### 10.3 RTNode's own announces

RTNode announces some destinations of its own, with its transport identity:
the probe responder (`rnstransport.probe`, when it is turned on), interface
discovery adverts (`rnstransport.discovery.interface`, §5), and path responses
for these when a node asks for a path to them. Each needs a stamp.

The stamp goes in an 18-byte extension at the end of the announce's app data,
after any app data the announce already carries (for a discovery advert,
after the advert's own 32-byte stamp), and the announce's signature covers it
like the rest of the app data:

| Bytes | Value |
|---|---|
| 0 | `C1` |
| 1 | `00` |
| 2–15 | the stamp (14 bytes) |
| 16–17 | the link cost the destination asks, `00 00` for none; RTNode asks none |

The stamp's material is the destination hash (16 bytes), the identity's
public key (64: X25519 then Ed25519) and the destination's name hash (10), 90
bytes in all, and RTNode makes it worth 25. A 1.6.2 node checks it, then
removes the extension, so what it hands on as app data is what the announce
carried before the extension was added.

The material holds nothing that changes between announces, so one stamp
serves a destination for good:
- **Search once, keep it in flash.** Find each destination's stamp once, in
  the background, and keep it in flash, stored under the destination hash so
  that a new identity searches again.
- **Announce as today until it is found.** Until a destination's stamp is
  found, its announces go out without one, as today; older nodes take them
  and 1.6.2 nodes drop them. When the stamp is found, announce the
  destination again at once.
- **Path responses too.** Path responses for these destinations carry the
  same extension.

Nodes older than 1.6 read a discovery advert's own stamp from the last 32
bytes of its app data. With the extension at the end they will refuse
RTNode's adverts once they are stamped, as they refuse the adverts of stock
1.6.2 nodes.

### 10.4 What does not change

- Announces RTNode relays or answers path requests with from its cache keep
  their bytes, stamp included.
- Link requests: RTNode relays them byte for byte. On 1.6 a link request's
  proof of work is its own key, so there is nothing to keep. RTNode makes no
  link requests of its own, and its destinations ask no link cost, so links
  to them need no stamp.
- RTNode drops nothing for lacking a stamp.

### 10.5 Searching without holding up the radio

A search must never hold up LoRa, TCP or Bluetooth. On ESP32 boards,
searches run in a FreeRTOS task of their own, `stamps`, at priority 1 on
core 0 (the loop runs on core 1), and it gives up the core for a tick after
every 2048 tries. Elsewhere a search runs 2 ms slices from `loop()`, as the
interface discovery stamp in `Advertise.h` does. Each search logs its time
and tries a second at NOTICE (`[STAMP]`), and an announce search logs its
progress every minute.

Measured on a Heltec V4 R8 (ESP32-S3, 240 MHz), 2026-12-07:
- About 38,800 tries a second for announce stamps, and 36,700 to 37,500
  for path request stamps made at boot.
- Announce stamps worth 25 took 893 s (34.6 million tries) for the probe
  and 1558 s (60.6 million) for the discovery advert. They run one after
  the other, so on a fresh board the advert was stamped 41 minutes after
  boot. After a restart both came from flash.
- RTNode's own path requests took 145 to 1308 ms (5,329 to 48,450 tries).
- Over 39 minutes of searching, the loop's longest pass was 279 ms and 99%
  of passes took 5 ms or less; over 19 minutes without a search, 265 ms and
  5 ms. The passes over 200 ms were TCP connect attempts.
- A 1.6.2 client behind RTNode found a path through it in 1.27 s while an
  announce search ran, and in 1.14 s and 1.35 s with none running.

#### Stamps from the web flasher

A computer finds an announce stamp far sooner than the board, so the
flasher pages (`docs/index.html`, `docs/expansion-kit/index.html`) give the
board its two after flashing, for updates and full installs alike. Once the
board has restarted, the page opens its USB serial port at 115200 baud,
asks which of its own announces (the probe and the discovery advert) have no
stamp yet, finds each in Web Workers on every core, and gives it to the
board. The board takes a stamp only if it is worth 25 over that
destination's material (§10.3); it then saves it as it saves one it found
itself, stops that search if one is running, and announces again with it.
Any other stamp is refused, and the board changes nothing and keeps
searching. RTNode still stamps nothing for the devices behind it.

- The frames are KISS, commands `CMD_STAMP_ASK` (0xA0) and
  `CMD_STAMP_GIVE` (0xA1) in `Framing.h`, laid out in
  `lib/microReticulum/src/StampExchange.h`. In firewall mode the USB serial
  port carries the log and `serial_write()` sends nothing, so the board
  writes each answer with one `Serial.write` among the log lines. UTF-8 log
  text never holds C0, so the page finds the frames by it.
- The advert is listed even while advertising is off. The board doesn't
  search for it then, but keeps a stamp given for it in flash, so the advert
  goes out stamped once advertising is turned on.
- The list holds only the announces the board has. On a board with no
  probe destination it holds the advert alone, and the page gives that one.
  An empty list means every one the board has is stamped, and the page says
  so.
- After a full install the board is in its setup portal, with no identity
  and nothing to stamp. It answers an ask with "starting", and the page
  waits up to 30 minutes for the restart that follows setup.
- Firmware without the exchange doesn't answer. The page gives up after
  30 s and says the board finds its stamps itself. The page says the same
  while it searches: closing it only leaves the work to the board.
- The search is `docs/stamps.js`, written from this section and checked
  against `tests/vectors/stamp_vectors.json` by `tests/web/run.sh`. It hashes
  the first 64 bytes of the material once; each try is then one SHA-256
  block. `crypto.subtle` isn't used: it costs an await per digest.

Measured on an M1 Mac (8 cores), 2026-12-07, with
`tests/web/search_bench.html` in the Claude app's browser pane (Chrome 156)
while the Mac carried other work: 10.9 million tries a second over 10
stamps worth 25 for the probe's material; 3.36 s a stamp on average, median
2.90 s, longest 8.47 s. Node on one M1 core: 3.2 million a second.

On the R8, 2026-12-07, after a full erase install: in the setup portal
the board answered "starting" to every ask. Once set up (its saved settings
written back, the filesystem left empty, so a fresh identity), it listed
the probe and the advert. It refused a stamp not worth 25 and kept
searching, and refused one for a hash it didn't list. The page's exchange
code, run from node through `tests/stamp_exchange.py --bridge`, gave both
stamps; the board took them and announced again at once. A 1.6.2 rnsd on
the local TCP server then got a probe reply on its first try, and after a
restart both stamps came from flash.

### 10.6 Vectors

`tests/vectors/stamp_vectors.json` holds, from stock Reticulum 1.6.2:
- `stamp_targets`: the three targets above.
- `path_request_stamp`: a request stamped worth 15.8 for a fixed destination
  and tag, sent by RTNode's test identity, and these cases, each with the data
  and the whole packet, and whether a 1.6.2 node with default settings takes
  it: `stamped` (taken), `relayed` (the same extension under another node's
  identity hash, taken), `unstamped` (48 bytes, dropped), `placeholder` (the
  zero extension, dropped), `weak` (a stamp worth 10 but not 15.8, dropped)
  and `other-tag` (the stamp under another tag, dropped).
- `announce_stamp`: RTNode's test identity, and for the probe and discovery
  destinations their material, a stamp worth 25, the extension and whole
  announces: the announce (taken), a path response for the probe (taken) and
  the same announce without a stamp (dropped).

`make_stamp_vectors.py --check` checks the file against this section without
Reticulum installed.
