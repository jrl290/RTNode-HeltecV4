// Proof-of-work stamps on path requests and announces (Reticulum 1.6), as
// RETICULUM_BEHAVIOUR.md §10 describes them.
//
// Plain C++17 with its own SHA-256 (FIPS 180-4), no Arduino and no heap, so
// tests/native builds it as it is and a search can run in a task of its own.
// RTNode only makes stamps; it never checks the ones it receives.

#ifndef RNS_STAMPS_H
#define RNS_STAMPS_H

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace RNS { namespace Stamps {

static const size_t STAMP_SIZE = 14;
static const size_t HASH_SIZE = 16;          // a destination or identity hash, a tag
static const size_t NAME_HASH_SIZE = 10;
static const size_t PUBLIC_KEY_SIZE = 64;    // X25519 then Ed25519

// Both extensions start with these two bytes, then the stamp.
static const uint8_t MARKER = 0xC1;
static const uint8_t MARKER_STAMPED = 0x00;

// A path request is destination hash, the sender's identity hash and a tag;
// a stamped one adds C1 00 and the stamp.
static const size_t PATH_REQUEST_SIZE = 3 * HASH_SIZE;
static const size_t PATH_REQUEST_EXTENSION_SIZE = 2 + STAMP_SIZE;
static const size_t STAMPED_PATH_REQUEST_SIZE = PATH_REQUEST_SIZE + PATH_REQUEST_EXTENSION_SIZE;
static const size_t PATH_REQUEST_MATERIAL_SIZE = 2 * HASH_SIZE;   // destination hash, tag

// An announce's extension: C1 00, the stamp, and the link cost the
// destination asks (none).
static const size_t ANNOUNCE_EXTENSION_SIZE = 2 + STAMP_SIZE + 2;
static const size_t ANNOUNCE_MATERIAL_SIZE = HASH_SIZE + PUBLIC_KEY_SIZE + NAME_HASH_SIZE;

// A stamp is worth a cost when SHA-256(material || stamp), read as one
// big-endian number, is no greater than the cost's target. Targets are held
// as eight big-endian 32-bit words, the same order SHA-256 leaves its state in.
struct Target { uint32_t w[8]; };

// Worth 25 (2^231): RTNode's announce stamps.
static const Target WORTH_25 = {{0x00000080, 0, 0, 0, 0, 0, 0, 0}};
// Worth 15.8: path request stamps.
static const Target WORTH_15_8 = {{0x000125e8, 0x57118000, 0, 0, 0, 0, 0, 0}};

// ─── SHA-256 ────────────────────────────────────────────────────────────────

static const uint32_t SHA256_K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static const uint32_t SHA256_IV[8] = {
	0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};

static inline uint32_t rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static inline uint32_t load_be32(const uint8_t* p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void store_be32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

// One 64-byte block into state.
static inline void sha256_block(uint32_t state[8], const uint8_t block[64]) {
	uint32_t w[64];
	for (int i = 0; i < 16; i++) { w[i] = load_be32(block + 4 * i); }
	for (int i = 16; i < 64; i++) {
		uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
	uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
	for (int i = 0; i < 64; i++) {
		uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + SHA256_K[i] + w[i];
		uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

// Pads the last len bytes of a message of total bytes into tail (64 or 128
// bytes long) and returns how many blocks the tail takes.
static inline size_t sha256_pad(uint8_t tail[128], const uint8_t* last, size_t len, uint64_t total) {
	memset(tail, 0, 128);
	if (len > 0) { memcpy(tail, last, len); }
	tail[len] = 0x80;
	size_t blocks = (len + 1 + 8 <= 64) ? 1 : 2;
	uint64_t bits = total * 8;
	for (int i = 0; i < 8; i++) { tail[blocks * 64 - 1 - i] = (uint8_t)(bits >> (8 * i)); }
	return blocks;
}

// SHA-256 state (big-endian words) of data.
static inline void sha256_words(const uint8_t* data, size_t len, uint32_t out[8]) {
	memcpy(out, SHA256_IV, sizeof(SHA256_IV));
	size_t full = len / 64;
	for (size_t i = 0; i < full; i++) { sha256_block(out, data + 64 * i); }
	uint8_t tail[128];
	size_t blocks = sha256_pad(tail, data + 64 * full, len - 64 * full, len);
	for (size_t i = 0; i < blocks; i++) { sha256_block(out, tail + 64 * i); }
}

static inline void sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
	uint32_t words[8];
	sha256_words(data, len, words);
	for (int i = 0; i < 8; i++) { store_be32(out + 4 * i, words[i]); }
}

// ─── Worth ──────────────────────────────────────────────────────────────────

// True when product (big-endian words) is no greater than target.
static inline bool at_most(const uint32_t product[8], const Target& target) {
	for (int i = 0; i < 8; i++) {
		if (product[i] != target.w[i]) { return product[i] < target.w[i]; }
	}
	return true;
}

static const size_t MAX_MATERIAL_SIZE = ANNOUNCE_MATERIAL_SIZE;

// The product SHA-256(material || stamp), as 32 bytes.
static inline void product(const uint8_t* material, size_t material_size, const uint8_t stamp[STAMP_SIZE], uint8_t out[32]) {
	uint8_t buffer[MAX_MATERIAL_SIZE + STAMP_SIZE];
	if (material_size > MAX_MATERIAL_SIZE) { memset(out, 0xFF, 32); return; }
	memcpy(buffer, material, material_size);
	memcpy(buffer + material_size, stamp, STAMP_SIZE);
	sha256(buffer, material_size + STAMP_SIZE, out);
}

static inline bool worth(const uint8_t* material, size_t material_size, const uint8_t stamp[STAMP_SIZE], const Target& target) {
	uint8_t out[32];
	product(material, material_size, stamp, out);
	uint32_t words[8];
	for (int i = 0; i < 8; i++) { words[i] = load_be32(out + 4 * i); }
	return at_most(words, target);
}

// ─── Path requests (§10.2) ──────────────────────────────────────────────────

// A received request counts as stamped when it is 64 bytes and bytes 48
// and 49 are C1 00. Its stamp's worth is left to the nodes further on.
static inline bool path_request_stamped(const uint8_t* data, size_t size) {
	return size == STAMPED_PATH_REQUEST_SIZE
		&& data[PATH_REQUEST_SIZE] == MARKER
		&& data[PATH_REQUEST_SIZE + 1] == MARKER_STAMPED;
}

// The destination hash, then the tag. The sender's identity hash is not
// stamped, so a request sent on under another identity keeps its stamp.
static inline void path_request_material(const uint8_t destination_hash[HASH_SIZE], const uint8_t tag[HASH_SIZE],
                                         uint8_t out[PATH_REQUEST_MATERIAL_SIZE]) {
	memcpy(out, destination_hash, HASH_SIZE);
	memcpy(out + HASH_SIZE, tag, HASH_SIZE);
}

static inline void path_request_extension(const uint8_t stamp[STAMP_SIZE], uint8_t out[PATH_REQUEST_EXTENSION_SIZE]) {
	out[0] = MARKER;
	out[1] = MARKER_STAMPED;
	memcpy(out + 2, stamp, STAMP_SIZE);
}

// ─── Announces (§10.3) ──────────────────────────────────────────────────────

// The destination hash, the identity's public key and the destination's name
// hash. Nothing in it changes between announces, so one stamp serves a
// destination for as long as its identity.
static inline void announce_material(const uint8_t destination_hash[HASH_SIZE], const uint8_t public_key[PUBLIC_KEY_SIZE],
                                     const uint8_t name_hash[NAME_HASH_SIZE], uint8_t out[ANNOUNCE_MATERIAL_SIZE]) {
	memcpy(out, destination_hash, HASH_SIZE);
	memcpy(out + HASH_SIZE, public_key, PUBLIC_KEY_SIZE);
	memcpy(out + HASH_SIZE + PUBLIC_KEY_SIZE, name_hash, NAME_HASH_SIZE);
}

// Goes at the end of the announce's app data, inside the signature.
static inline void announce_extension(const uint8_t stamp[STAMP_SIZE], uint8_t out[ANNOUNCE_EXTENSION_SIZE]) {
	out[0] = MARKER;
	out[1] = MARKER_STAMPED;
	memcpy(out + 2, stamp, STAMP_SIZE);
	out[2 + STAMP_SIZE] = 0x00;       // link cost: none
	out[2 + STAMP_SIZE + 1] = 0x00;
}

// ─── Search ─────────────────────────────────────────────────────────────────

// Tries stamps one after another, counting up from a starting stamp, until
// one is worth the target. Every full 64-byte block of material is hashed
// once at the start, so a try costs one SHA-256 block for both kinds of
// material (32 bytes for a path request, 90 for an announce).
class Search {
public:
	// False when the material is too long.
	bool begin(const uint8_t* material, size_t material_size, const uint8_t start[STAMP_SIZE], const Target& target) {
		if (material_size > MAX_MATERIAL_SIZE) { return false; }
		_target = target;
		_tries = 0;
		memcpy(_midstate, SHA256_IV, sizeof(SHA256_IV));
		size_t full = material_size / 64;
		for (size_t i = 0; i < full; i++) { sha256_block(_midstate, material + 64 * i); }
		size_t rest = material_size - 64 * full;
		uint8_t last[64 + STAMP_SIZE];
		memcpy(last, material + 64 * full, rest);
		memcpy(last + rest, start, STAMP_SIZE);
		_blocks = sha256_pad(_tail, last, rest + STAMP_SIZE, material_size + STAMP_SIZE);
		_stamp_at = rest;
		return true;
	}

	// Tries up to count stamps. True once one is worth the target; it is then
	// stamp(), and the next run() goes on from the stamp after it.
	bool run(uint32_t count) {
		uint32_t state[8];
		for (uint32_t n = 0; n < count; n++) {
			memcpy(state, _midstate, sizeof(state));
			for (size_t i = 0; i < _blocks; i++) { sha256_block(state, _tail + 64 * i); }
			_tries++;
			bool found = at_most(state, _target);
			if (found) {
				memcpy(_found, _tail + _stamp_at, STAMP_SIZE);
			}
			next();
			if (found) { return true; }
		}
		return false;
	}

	const uint8_t* stamp() const { return _found; }
	uint64_t tries() const { return _tries; }

private:
	// Counts the stamp up as one big-endian number.
	void next() {
		uint8_t* s = _tail + _stamp_at;
		for (int i = STAMP_SIZE - 1; i >= 0 && ++s[i] == 0; i--) {}
	}

	Target _target = {{0}};
	uint32_t _midstate[8] = {0};
	uint8_t _tail[128] = {0};
	size_t _blocks = 1;
	size_t _stamp_at = 0;
	uint8_t _found[STAMP_SIZE] = {0};
	uint64_t _tries = 0;
};

} }

#endif
