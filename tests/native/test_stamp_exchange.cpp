// Host-side tests for lib/microReticulum/src/StampExchange.h: the frames the
// board answers the web flasher with, and which given stamps it takes, using
// the announce stamps in tests/vectors/stamp_vectors.json.
// Run with tests/native/run.sh; no board needed.

#include "../../lib/microReticulum/src/StampExchange.h"

#include "vectors.h"

using namespace RNS::Stamps;
using namespace RNS::Stamps::Exchange;

// Undoes frame(): the command and payload of one frame, or false when it
// isn't one.
static bool unframe(const Bytes& frame, uint8_t& command, Bytes& payload) {
    payload.clear();
    if (frame.size() < 3 || frame.front() != FRAME_END || frame.back() != FRAME_END) { return false; }
    command = frame[1];
    for (size_t i = 2; i + 1 < frame.size(); i++) {
        uint8_t b = frame[i];
        if (b == FRAME_END) { return false; }
        if (b == FRAME_ESCAPE) {
            if (i + 2 >= frame.size()) { return false; }
            b = frame[++i];
            if (b == ESCAPED_END) { payload.push_back(FRAME_END); }
            else if (b == ESCAPED_ESCAPE) { payload.push_back(FRAME_ESCAPE); }
            else { return false; }
        }
        else { payload.push_back(b); }
    }
    return true;
}

static Bytes framed(uint8_t command, const Bytes& payload) {
    Bytes out(FRAME_CAPACITY);
    out.resize(frame(command, payload.data(), payload.size(), out.data(), out.size()));
    return out;
}

static void frames_escape_fend_and_fesc() {
    Bytes payload = {0x01, FRAME_END, 0x02, FRAME_ESCAPE, 0x03, ESCAPED_END, ESCAPED_ESCAPE};
    Bytes out = framed(COMMAND_ASK, payload);
    Bytes expected = {FRAME_END, COMMAND_ASK, 0x01, FRAME_ESCAPE, ESCAPED_END, 0x02, FRAME_ESCAPE, ESCAPED_ESCAPE, 0x03, ESCAPED_END, ESCAPED_ESCAPE, FRAME_END};
    check(out == expected, "C0 and DB inside a frame go as DB DC and DB DD");

    uint8_t command = 0;
    Bytes back;
    check(unframe(out, command, back) && command == COMMAND_ASK && back == payload, "a frame decodes to its command and payload");

    // Every byte value, as the longest answer could carry them.
    Bytes all(ASK_ANSWER_MAX_SIZE);
    for (size_t i = 0; i < all.size(); i++) { all[i] = (uint8_t)(i * 7); }
    out = framed(COMMAND_ASK, all);
    check(!out.empty() && unframe(out, command, back) && back == all, "the longest ask answer round-trips");

    Bytes full(ASK_ANSWER_MAX_SIZE, FRAME_END);
    out = framed(COMMAND_ASK, full);
    check(out.size() == 3 + 2 * full.size(), "the longest ask answer fits with every byte escaped");

    uint8_t small[8];
    check(frame(COMMAND_ASK, all.data(), all.size(), small, sizeof(small)) == 0, "a frame that does not fit is not written");
}

static void given_stamps(const Json& v) {
    for (const Json& destination : v["announce_stamp"]["destinations"].items) {
        const std::string& name = destination["destination"].string;
        Bytes material = hex(destination["material"].string);
        Bytes stamp = hex(destination["stamp"].string);
        check(material.size() == ANNOUNCE_MATERIAL_SIZE && stamp.size() == STAMP_SIZE, name + ": vector sizes");
        if (material.size() != ANNOUNCE_MATERIAL_SIZE || stamp.size() != STAMP_SIZE) { continue; }

        check(answer(material.data(), stamp.data()) == ANSWER_ACCEPTED, name + ": the vector's stamp is accepted");
        check(answer(nullptr, stamp.data()) == ANSWER_NOT_WAITING, name + ": refused when no announce waits under the hash");

        for (size_t i = 0; i < STAMP_SIZE; i++) {
            Bytes changed = stamp;
            changed[i] ^= 0x01;
            check(answer(material.data(), changed.data()) == ANSWER_NOT_WORTH, name + ": refused with byte " + std::to_string(i) + " of the stamp changed");
        }
        Bytes other = material;
        other[HASH_SIZE] ^= 0x01;   // another public key
        check(answer(other.data(), stamp.data()) == ANSWER_NOT_WORTH, name + ": refused for another identity's material");

        // The give the page sends, and the board's answer, as bytes.
        Bytes give = material;
        give.resize(HASH_SIZE);
        give.insert(give.end(), stamp.begin(), stamp.end());
        check(give.size() == GIVE_SIZE, name + ": a give carries the hash and the stamp");
        uint8_t command = 0;
        Bytes back;
        check(unframe(framed(COMMAND_GIVE, give), command, back) && command == COMMAND_GIVE && back == give, name + ": the give round-trips");
    }

    // A ready board listing both announces.
    Bytes ask = {READY};
    for (const Json& destination : v["announce_stamp"]["destinations"].items) {
        Bytes material = hex(destination["material"].string);
        ask.insert(ask.end(), material.begin(), material.end());
    }
    check(ask.size() <= ASK_ANSWER_MAX_SIZE, "both own announces fit in one ask answer");
    uint8_t command = 0;
    Bytes back;
    check(unframe(framed(COMMAND_ASK, ask), command, back) && back == ask, "the ask answer with both materials round-trips");
}

int main() {
    Json vectors = load_vectors();
    frames_escape_fend_and_fesc();
    given_stamps(vectors);
    if (failures) {
        std::fprintf(stderr, "test_stamp_exchange: %d failures\n", failures);
        return 1;
    }
    std::printf("test_stamp_exchange: ok\n");
    return 0;
}
