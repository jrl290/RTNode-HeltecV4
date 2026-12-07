// The exchange over USB serial through which the web flasher gives the board
// the stamps for its own announces (RETICULUM_BEHAVIOUR.md §10.5). A
// computer's browser finds a stamp worth 25 in seconds; an R8 took 15 and 26
// minutes for its two. Only the board's own announces take part: RTNode
// stamps nothing for the devices behind it.
//
// Frames are KISS (C0 starts and ends one; C0 and DB inside are sent as
// DB DC and DB DD), written among the board's log text:
//
//   ask      page:  C0 A0 01 C0
//            board: C0 A0 <state> <material 90>... C0
//   give     page:  C0 A1 <destination hash 16> <stamp 14> C0
//            board: C0 A1 <answer> <destination hash 16> C0
//
// The board lists one material for each own announce that has no stamp
// yet; a material starts with its destination hash. A ready board that
// lists none needs nothing. The board saves a stamp it accepts as it saves
// one it found itself, so either way the search is done once.
//
// Plain C++, so tests/native builds it as it is.

#ifndef RNS_STAMP_EXCHANGE_H
#define RNS_STAMP_EXCHANGE_H

#include "Stamps.h"

namespace RNS { namespace Stamps { namespace Exchange {

static const uint8_t FRAME_END = 0xC0;
static const uint8_t FRAME_ESCAPE = 0xDB;
static const uint8_t ESCAPED_END = 0xDC;
static const uint8_t ESCAPED_ESCAPE = 0xDD;

static const uint8_t COMMAND_ASK = 0xA0;
static const uint8_t COMMAND_GIVE = 0xA1;

// The ask's state byte.
static const uint8_t STARTING = 0x00;        // the board has not set up its announces yet; ask again
static const uint8_t READY = 0x01;

// The give's answer byte.
static const uint8_t ANSWER_STARTING = 0x00;
static const uint8_t ANSWER_ACCEPTED = 0x01;
static const uint8_t ANSWER_NOT_WORTH = 0x02;      // the stamp is not worth 25 for that destination
static const uint8_t ANSWER_NOT_WAITING = 0x03;    // no own announce under that hash waits for a stamp

static const size_t GIVE_SIZE = HASH_SIZE + STAMP_SIZE;
static const size_t GIVE_ANSWER_SIZE = 1 + HASH_SIZE;

// The probe and the interface advert.
static const size_t MAX_ENTRIES = 2;
static const size_t ASK_ANSWER_MAX_SIZE = 1 + MAX_ENTRIES * ANNOUNCE_MATERIAL_SIZE;

// Room for the longest frame with every byte escaped.
static const size_t FRAME_CAPACITY = 3 + 2 * ASK_ANSWER_MAX_SIZE;

// Writes command and payload as one frame into out. Returns its size, or 0
// when it does not fit in capacity.
static inline size_t frame(uint8_t command, const uint8_t* payload, size_t size, uint8_t* out, size_t capacity) {
	size_t n = 0;
	if (capacity < 3) { return 0; }
	out[n++] = FRAME_END;
	out[n++] = command;
	for (size_t i = 0; i < size; i++) {
		if (n + 3 > capacity) { return 0; }
		uint8_t b = payload[i];
		if (b == FRAME_END) { out[n++] = FRAME_ESCAPE; out[n++] = ESCAPED_END; }
		else if (b == FRAME_ESCAPE) { out[n++] = FRAME_ESCAPE; out[n++] = ESCAPED_ESCAPE; }
		else { out[n++] = b; }
	}
	out[n++] = FRAME_END;
	return n;
}

// The answer to a stamp given for the announce whose material is given;
// material is null when none of the board's own announces under the hash
// waits for a stamp.
static inline uint8_t answer(const uint8_t* material, const uint8_t stamp[STAMP_SIZE]) {
	if (material == nullptr) { return ANSWER_NOT_WAITING; }
	return worth(material, ANNOUNCE_MATERIAL_SIZE, stamp, WORTH_25) ? ANSWER_ACCEPTED : ANSWER_NOT_WORTH;
}

} } }

#endif
