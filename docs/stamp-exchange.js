// The web flasher's side of the stamp exchange. After flashing, the page
// asks the board which of its own announces still need a stamp, finds each
// stamp in Web Workers on every core, and gives it to the board, which
// checks it and announces again with it. If the page is closed first, the
// board finds the stamps itself.
//
// Frames (lib/microReticulum/src/StampExchange.h has the board's side):
//   ask   page C0 A0 01 C0            board C0 A0 <state> <material 90>... C0
//   give  page C0 A1 <hash 16> <stamp 14> C0
//                                     board C0 A1 <answer> <hash 16> C0
// C0 and DB inside a frame go as DB DC and DB DD. The board's answers come
// among its log lines on the same port.

import { STAMP_SIZE, HASH_SIZE, ANNOUNCE_MATERIAL_SIZE, WORTH_25, worth, concat, toHex } from './stamps.js';

export const ASK = 0xa0;
export const GIVE = 0xa1;

export const STARTING = 0x00;
export const READY = 0x01;

export const ACCEPTED = 0x01;
export const NOT_WORTH = 0x02;
export const NOT_WAITING = 0x03;

const END = 0xc0;
const ESCAPE = 0xdb;
const ESCAPED_END = 0xdc;
const ESCAPED_ESCAPE = 0xdd;

// The probe and the interface advert.
const MAX_ENTRIES = 2;
const LONGEST = 1 + 1 + MAX_ENTRIES * ANNOUNCE_MATERIAL_SIZE;

export function frame(command, payload = new Uint8Array(0)) {
  const out = [END, command];
  for (const b of payload) {
    if (b === END) out.push(ESCAPE, ESCAPED_END);
    else if (b === ESCAPE) out.push(ESCAPE, ESCAPED_ESCAPE);
    else out.push(b);
  }
  out.push(END);
  return Uint8Array.from(out);
}

function wellFormed(command, payload) {
  if (command === ASK) {
    const entries = (payload.length - 1) / ANNOUNCE_MATERIAL_SIZE;
    return payload.length >= 1 && (payload[0] === STARTING || payload[0] === READY)
      && Number.isInteger(entries) && entries <= MAX_ENTRIES;
  }
  if (command === GIVE) return payload.length === 1 + HASH_SIZE;
  return false;
}

// Picks the board's answers out of its serial output. Log text is UTF-8,
// which never holds a C0 byte, so every C0 ends one frame and starts the
// next. Text between two frames reads as a frame with some other command,
// or too long, and is dropped, as is a frame without its exact length.
export class FrameReader {
  constructor() {
    this.bytes = [];
    this.open = false;
    this.escape = false;
    this.bad = false;
  }

  push(chunk) {
    const frames = [];
    for (const b of chunk) {
      if (b === END) {
        if (this.open && !this.bad && this.bytes.length >= 1) {
          const command = this.bytes[0];
          const payload = Uint8Array.from(this.bytes.slice(1));
          if (wellFormed(command, payload)) frames.push({ command, payload });
        }
        this.bytes = [];
        this.open = true;
        this.escape = false;
        this.bad = false;
        continue;
      }
      if (!this.open || this.bad) continue;
      if (this.escape) {
        this.escape = false;
        if (b === ESCAPED_END) this.bytes.push(END);
        else if (b === ESCAPED_ESCAPE) this.bytes.push(ESCAPE);
        else this.bad = true;
      } else if (b === ESCAPE) {
        this.escape = true;
      } else {
        this.bytes.push(b);
      }
      if (this.bytes.length > LONGEST) this.bad = true;
    }
    return frames;
  }
}

// Sends frames through write(bytes) and hands each answer to the request
// waiting for it. Feed it everything read from the port. An answer that
// nobody waits for, such as one to an ask that already timed out, is
// dropped.
export class FrameLink {
  constructor(write) {
    this.write = write;
    this.reader = new FrameReader();
    this.waiting = [];
  }

  feed(chunk) {
    for (const f of this.reader.push(chunk)) {
      const i = this.waiting.findIndex((w) => w.command === f.command && w.match(f.payload));
      if (i >= 0) this.waiting.splice(i, 1)[0].resolve(f.payload);
    }
  }

  // The answer's payload, or null after ms without one.
  async request(command, payload, ms, match = () => true) {
    let waiter;
    const answer = new Promise((resolve) => { waiter = { command, match, resolve }; });
    this.waiting.push(waiter);
    const timer = setTimeout(() => {
      const i = this.waiting.indexOf(waiter);
      if (i >= 0) this.waiting.splice(i, 1);
      waiter.resolve(null);
    }, ms);
    try {
      await this.write(frame(command, payload));
    } catch (e) {
      clearTimeout(timer);
      const i = this.waiting.indexOf(waiter);
      if (i >= 0) this.waiting.splice(i, 1);
      throw e;
    }
    const result = await answer;
    clearTimeout(timer);
    return result;
  }
}

function materials(payload) {
  const out = [];
  for (let at = 1; at < payload.length; at += ANNOUNCE_MATERIAL_SIZE) {
    out.push(payload.slice(at, at + ANNOUNCE_MATERIAL_SIZE));
  }
  return out;
}

const pause = (ms) => new Promise((r) => setTimeout(r, ms));

// Runs the exchange over link (a FrameLink).
//   search(material, onTries, signal) finds a stamp worth 25: it resolves
//     to { stamp, tries } and calls onTries(total) as it goes.
//   status(event) is told each step, for the page to show.
//   answerWithinMs: how long the board has to answer at all after its
//     reset. A configured board answers once it has started Reticulum;
//     one in its setup portal answers "starting" at once.
//   readyWithinMs: how long a board that answers "starting" has to become
//     ready, which takes someone saving its settings in the setup portal.
// Resolves to one of
//   { outcome: 'silent' }    no answer: firmware without the exchange
//   { outcome: 'starting' }  still "starting" when readyWithinMs ran out
//   { outcome: 'nothing' }   every own announce already has a stamp
//   { outcome: 'given', results: [{ hash, tries, ms, answer }], left }
//     left: hashes the board still lists afterwards, or null if it didn't say
export async function runExchange(link, {
  search, status = () => {}, answerWithinMs = 30000, readyWithinMs = 30 * 60000, signal,
} = {}) {
  let deadline = Date.now() + answerWithinMs;
  let answered = false;
  let needed = null;
  status({ step: 'asking' });
  while (needed === null && Date.now() < deadline) {
    if (signal?.aborted) throw signal.reason ?? new Error('stopped');
    const payload = await link.request(ASK, Uint8Array.of(1), 1000);
    if (payload === null) continue;
    if (payload[0] === READY) { needed = materials(payload); break; }
    if (!answered) {
      answered = true;
      deadline = Date.now() + readyWithinMs;
      status({ step: 'setup' });
    }
    await pause(1000);
  }
  if (needed === null) return { outcome: answered ? 'starting' : 'silent' };
  if (needed.length === 0) return { outcome: 'nothing' };

  const results = [];
  for (let i = 0; i < needed.length; i++) {
    const material = needed[i];
    const hash = material.slice(0, HASH_SIZE);
    const started = Date.now();
    status({ step: 'searching', index: i, count: needed.length, hash: toHex(hash), tries: 0, ms: 0 });
    const { stamp, tries } = await search(material, (total) => {
      status({ step: 'searching', index: i, count: needed.length, hash: toHex(hash), tries: total, ms: Date.now() - started });
    }, signal);
    const ms = Date.now() - started;
    if (stamp.length !== STAMP_SIZE || !worth(material, stamp, WORTH_25)) {
      throw new Error('the search returned a stamp that is not worth 25');
    }
    status({ step: 'giving', index: i, count: needed.length, hash: toHex(hash), tries, ms });
    const answer = await link.request(GIVE, concat(hash, stamp), 5000,
      (p) => toHex(p.subarray(1)) === toHex(hash));
    const result = { hash: toHex(hash), tries, ms, answer: answer === null ? null : answer[0] };
    results.push(result);
    status({ step: 'given', index: i, count: needed.length, ...result });
  }

  const after = await link.request(ASK, Uint8Array.of(1), 2000);
  const left = after !== null && after[0] === READY ? materials(after).map((m) => toHex(m.slice(0, HASH_SIZE))) : null;
  return { outcome: 'given', results, left };
}

// Finds a stamp worth 25 with one Web Worker per core, each counting up
// from its own random stamp.
export function searchWithWorkers(material, onTries, signal) {
  const cores = Math.max(1, navigator.hardwareConcurrency || 4);
  return new Promise((resolve, reject) => {
    const workers = [];
    let total = 0;
    const stop = () => { for (const w of workers) w.terminate(); };
    if (signal) {
      if (signal.aborted) { reject(signal.reason ?? new Error('stopped')); return; }
      signal.addEventListener('abort', () => { stop(); reject(signal.reason ?? new Error('stopped')); }, { once: true });
    }
    for (let i = 0; i < cores; i++) {
      const worker = new Worker(new URL('./stamp-worker.js', import.meta.url), { type: 'module' });
      worker.onmessage = (event) => {
        total += event.data.tries;
        if (event.data.stamp) {
          stop();
          resolve({ stamp: event.data.stamp, tries: total });
        } else {
          onTries(total);
        }
      };
      worker.onerror = (event) => { stop(); reject(new Error('stamp search failed: ' + (event.message || 'worker error'))); };
      const start = crypto.getRandomValues(new Uint8Array(STAMP_SIZE));
      worker.postMessage({ material, start, target: WORTH_25 });
      workers.push(worker);
    }
  });
}
