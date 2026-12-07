// Announce stamps (RETICULUM_BEHAVIOUR.md §10.3) for the web flasher: the
// page finds the stamps for the board's own announces and gives them to it
// over USB serial (stamp-exchange.js).
//
// A stamp is 14 bytes. It is worth a cost when SHA-256(material || stamp),
// read as one big-endian number, is no greater than the cost's target. An
// announce's material is 90 bytes: destination hash, public key, name hash.
//
// SHA-256 is written out here (FIPS 180-4) rather than taken from
// crypto.subtle, which costs an await per digest. A search hashes the
// material's first 64 bytes once; each try is then one block.

export const STAMP_SIZE = 14;
export const HASH_SIZE = 16;
export const ANNOUNCE_MATERIAL_SIZE = 90;

// Targets as eight big-endian 32-bit words. Worth 25 is 2^231.
export const WORTH_25 = Uint32Array.of(0x00000080, 0, 0, 0, 0, 0, 0, 0);

const K = Int32Array.of(
  0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
  0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
  0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
  0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
  0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
  0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
  0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
  0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
);

const IV = Int32Array.of(
  0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
);

// Hashes one 64-byte block, given as 16 words, into state (8 words). Rounds
// before round `from` are skipped: state then holds the working variables
// after them and w their schedule words.
function block(state, w, from = 0, h = state) {
  for (let i = 16; i < 64; i++) {
    const x = w[i - 15], y = w[i - 2];
    const s0 = ((x >>> 7) | (x << 25)) ^ ((x >>> 18) | (x << 14)) ^ (x >>> 3);
    const s1 = ((y >>> 17) | (y << 15)) ^ ((y >>> 19) | (y << 13)) ^ (y >>> 10);
    w[i] = (w[i - 16] + s0 + w[i - 7] + s1) | 0;
  }
  let a = state[0], b = state[1], c = state[2], d = state[3];
  let e = state[4], f = state[5], g = state[6], hh = state[7];
  for (let i = from; i < 64; i++) {
    const S1 = ((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7));
    const t1 = (hh + S1 + ((e & f) ^ (~e & g)) + K[i] + w[i]) | 0;
    const S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
    const t2 = (S0 + ((a & b) ^ (a & c) ^ (b & c))) | 0;
    hh = g; g = f; f = e; e = (d + t1) | 0;
    d = c; c = b; b = a; a = (t1 + t2) | 0;
  }
  state[0] = (h[0] + a) | 0; state[1] = (h[1] + b) | 0; state[2] = (h[2] + c) | 0; state[3] = (h[3] + d) | 0;
  state[4] = (h[4] + e) | 0; state[5] = (h[5] + f) | 0; state[6] = (h[6] + g) | 0; state[7] = (h[7] + hh) | 0;
}

function readWords(bytes, offset, w) {
  for (let i = 0; i < 16; i++) {
    const j = offset + 4 * i;
    w[i] = (bytes[j] << 24) | (bytes[j + 1] << 16) | (bytes[j + 2] << 8) | bytes[j + 3];
  }
}

// The message with SHA-256's padding: a 0x80 byte, zeros, then the length
// in bits as a 64-bit big-endian number, to a multiple of 64 bytes.
function padded(bytes, totalLength = bytes.length) {
  const size = Math.ceil((bytes.length + 9) / 64) * 64;
  const out = new Uint8Array(size);
  out.set(bytes);
  out[bytes.length] = 0x80;
  const bits = totalLength * 8;
  const view = new DataView(out.buffer);
  view.setUint32(size - 8, Math.floor(bits / 0x100000000));
  view.setUint32(size - 4, bits >>> 0);
  return out;
}

export function sha256(bytes) {
  const message = padded(bytes);
  const state = Int32Array.from(IV);
  const w = new Int32Array(64);
  for (let offset = 0; offset < message.length; offset += 64) {
    readWords(message, offset, w);
    block(state, w);
  }
  const out = new Uint8Array(32);
  const view = new DataView(out.buffer);
  for (let i = 0; i < 8; i++) view.setInt32(4 * i, state[i]);
  return out;
}

function atMost(product, target) {
  for (let i = 0; i < 8; i++) {
    const p = product[i] >>> 0;
    if (p !== target[i]) return p < target[i];
  }
  return true;
}

export function worth(material, stamp, target) {
  const digest = sha256(concat(material, stamp));
  const words = new Uint32Array(8);
  const view = new DataView(digest.buffer);
  for (let i = 0; i < 8; i++) words[i] = view.getUint32(4 * i);
  return atMost(words, target);
}

export function targetFromHex(text) {
  const bytes = fromHex(text);
  const view = new DataView(bytes.buffer);
  const out = new Uint32Array(8);
  for (let i = 0; i < 8; i++) out[i] = view.getUint32(4 * i);
  return out;
}

export function fromHex(text) {
  const out = new Uint8Array(text.length / 2);
  for (let i = 0; i < out.length; i++) out[i] = parseInt(text.substr(2 * i, 2), 16);
  return out;
}

export function toHex(bytes) {
  return Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join('');
}

export function concat(...parts) {
  const out = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  let at = 0;
  for (const p of parts) { out.set(p, at); at += p.length; }
  return out;
}

// Tries stamps one after another, counting up from start as one big-endian
// number, until one is worth the target. The material's whole 64-byte
// blocks, and the rounds of the last block that come before the stamp, are
// hashed once; the rest of the material, the stamp and the padding must fit
// in that last block (true for 32 and 90 bytes of material).
export class Search {
  constructor(material, start, target) {
    const full = Math.floor(material.length / 64) * 64;
    const rest = material.length - full;
    if (rest + STAMP_SIZE + 9 > 64) throw new Error('material too long for one last block');

    this.target = Uint32Array.from(target);
    this.tries = 0;
    this.found = null;

    const w = new Int32Array(64);
    const mid = Int32Array.from(IV);
    for (let offset = 0; offset < full; offset += 64) {
      readWords(material, offset, w);
      block(mid, w);
    }
    this.mid = mid;

    this.tail = padded(concat(material.subarray(full), start), material.length + STAMP_SIZE);
    this.stampAt = rest;
    this.w = new Int32Array(64);
    readWords(this.tail, 0, this.w);

    // Rounds over the words before the first one the stamp touches don't
    // change between tries.
    this.from = this.stampAt >> 2;
    this.early = Int32Array.from(mid);
    this.runRounds(this.early, this.from);

    this.last = this.stampAt + STAMP_SIZE - 1;
    this.lastWord = this.last >> 2;
    this.lastShift = 8 * (3 - (this.last & 3));
  }

  runRounds(state, count) {
    let a = state[0], b = state[1], c = state[2], d = state[3];
    let e = state[4], f = state[5], g = state[6], hh = state[7];
    for (let i = 0; i < count; i++) {
      const S1 = ((e >>> 6) | (e << 26)) ^ ((e >>> 11) | (e << 21)) ^ ((e >>> 25) | (e << 7));
      const t1 = (hh + S1 + ((e & f) ^ (~e & g)) + K[i] + this.w[i]) | 0;
      const S0 = ((a >>> 2) | (a << 30)) ^ ((a >>> 13) | (a << 19)) ^ ((a >>> 22) | (a << 10));
      const t2 = (S0 + ((a & b) ^ (a & c) ^ (b & c))) | 0;
      hh = g; g = f; f = e; e = (d + t1) | 0;
      d = c; c = b; b = a; a = (t1 + t2) | 0;
    }
    state[0] = a; state[1] = b; state[2] = c; state[3] = d;
    state[4] = e; state[5] = f; state[6] = g; state[7] = hh;
  }

  // Tries up to count stamps. True once one is worth the target; it is then
  // this.found, and the next run() goes on from the stamp after it.
  run(count) {
    const w = this.w, mid = this.mid, early = this.early, target = this.target;
    const t0 = target[0];
    const state = new Int32Array(8);
    for (let n = 0; n < count; n++) {
      state.set(early);
      block(state, w, this.from, mid);
      this.tries++;
      const p0 = state[0] >>> 0;
      const found = p0 < t0 || (p0 === t0 && atMost(state, target));
      if (found) this.found = this.tail.slice(this.stampAt, this.stampAt + STAMP_SIZE);
      this.next();
      if (found) return true;
    }
    return false;
  }

  next() {
    const tail = this.tail;
    if (tail[this.last] !== 0xff) {
      tail[this.last]++;
      this.w[this.lastWord] = (this.w[this.lastWord] + (1 << this.lastShift)) | 0;
      return;
    }
    for (let i = this.last; i >= this.stampAt; i--) {
      tail[i] = (tail[i] + 1) & 0xff;
      if (tail[i] !== 0) break;
    }
    readWords(tail, 0, this.w);
  }
}
