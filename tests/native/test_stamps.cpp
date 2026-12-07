// Host-side tests for lib/microReticulum/src/Stamps.h against
// tests/vectors/stamp_vectors.json (made with stock Reticulum 1.6.2), as
// RETICULUM_BEHAVIOUR.md §10 describes stamps.
// Run with tests/native/run.sh; no board needed.

#include "../../lib/microReticulum/src/Stamps.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace RNS::Stamps;
using Bytes = std::vector<uint8_t>;

static int failures = 0;

static void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        failures++;
    }
}

// ─── Just enough JSON for the vector file ───────────────────────────────────

struct Json {
    enum Kind { NUL, BOOL, NUMBER, STRING, ARRAY, OBJECT } kind = NUL;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Json> items;
    std::map<std::string, Json> fields;

    const Json& operator[](const std::string& key) const {
        static const Json missing;
        auto it = fields.find(key);
        if (it == fields.end()) {
            std::fprintf(stderr, "FAIL: vector field %s missing\n", key.c_str());
            failures++;
            return missing;
        }
        return it->second;
    }
};

class Parser {
public:
    explicit Parser(const std::string& text) : _text(text) {}

    Json value() {
        space();
        Json out;
        char c = peek();
        if (c == '{') {
            out.kind = Json::OBJECT;
            _at++;
            space();
            if (peek() == '}') { _at++; return out; }
            for (;;) {
                space();
                std::string key = string();
                space();
                expect(':');
                out.fields[key] = value();
                space();
                if (peek() == ',') { _at++; continue; }
                expect('}');
                return out;
            }
        }
        if (c == '[') {
            out.kind = Json::ARRAY;
            _at++;
            space();
            if (peek() == ']') { _at++; return out; }
            for (;;) {
                out.items.push_back(value());
                space();
                if (peek() == ',') { _at++; continue; }
                expect(']');
                return out;
            }
        }
        if (c == '"') { out.kind = Json::STRING; out.string = string(); return out; }
        if (_text.compare(_at, 4, "true") == 0) { _at += 4; out.kind = Json::BOOL; out.boolean = true; return out; }
        if (_text.compare(_at, 5, "false") == 0) { _at += 5; out.kind = Json::BOOL; return out; }
        if (_text.compare(_at, 4, "null") == 0) { _at += 4; return out; }
        size_t used = 0;
        out.kind = Json::NUMBER;
        out.number = std::stod(_text.substr(_at, 32), &used);
        _at += used;
        return out;
    }

private:
    char peek() const { return _at < _text.size() ? _text[_at] : '\0'; }
    void space() { while (_at < _text.size() && std::isspace((unsigned char)_text[_at])) { _at++; } }
    void expect(char c) {
        if (peek() != c) {
            std::fprintf(stderr, "vector file: expected '%c' at %zu\n", c, _at);
            std::exit(2);
        }
        _at++;
    }
    // The vector file's strings are hex, names and plain sentences: no escapes
    // beyond \" and \\.
    std::string string() {
        expect('"');
        std::string out;
        while (peek() != '"') {
            if (peek() == '\\') { _at++; }
            out += _text[_at++];
        }
        _at++;
        return out;
    }

    const std::string& _text;
    size_t _at = 0;
};

static Json load_vectors() {
    std::string here = __FILE__;
    size_t slash = here.rfind('/');
    std::string folder = slash == std::string::npos ? "." : here.substr(0, slash);
    std::string path = folder + "/../vectors/stamp_vectors.json";
    std::ifstream file(path);
    if (!file) {
        std::fprintf(stderr, "cannot open %s\n", path.c_str());
        std::exit(2);
    }
    std::stringstream text;
    text << file.rdbuf();
    std::string body = text.str();
    return Parser(body).value();
}

static Bytes hex(const std::string& text) {
    Bytes out;
    for (size_t i = 0; i + 1 < text.size(); i += 2) {
        out.push_back((uint8_t)std::strtoul(text.substr(i, 2).c_str(), nullptr, 16));
    }
    return out;
}

static Bytes slice(const Bytes& bytes, size_t from, size_t count) {
    if (from > bytes.size()) { return {}; }
    count = std::min(count, bytes.size() - from);
    return Bytes(bytes.begin() + from, bytes.begin() + from + count);
}

static Bytes join(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const Bytes& part : parts) { out.insert(out.end(), part.begin(), part.end()); }
    return out;
}

static Bytes target_bytes(const Target& target) {
    Bytes out(32);
    for (int i = 0; i < 8; i++) { store_be32(out.data() + 4 * i, target.w[i]); }
    return out;
}

static Bytes product_of(const Bytes& material, const Bytes& stamp) {
    Bytes out(32);
    product(material.data(), material.size(), stamp.data(), out.data());
    return out;
}

// The stamp counted back by n, as Search counts it up.
static Bytes stamp_before(Bytes stamp, uint32_t n) {
    while (n-- > 0) {
        for (int i = (int)stamp.size() - 1; i >= 0 && stamp[i]-- == 0; i--) {}
    }
    return stamp;
}

// ─── Targets and worth (§10.1) ──────────────────────────────────────────────

static void targets_match_the_vectors(const Json& v) {
    for (const Json& example : v["stamp_targets"]["examples"].items) {
        double cost = example["cost"].number;
        Bytes target = hex(example["target"].string);
        if (cost == 25.0) {
            check(target_bytes(WORTH_25) == target, "the target for 25 is the vectors'");
        }
        else if (cost == 15.8) {
            check(target_bytes(WORTH_15_8) == target, "the target for 15.8 is the vectors'");
        }
    }
}

static void worth_is_product_at_most_target() {
    uint32_t product[8];
    for (int i = 0; i < 8; i++) { product[i] = WORTH_15_8.w[i]; }
    check(at_most(product, WORTH_15_8), "a product equal to the target is worth it");
    product[7] = 1;
    check(!at_most(product, WORTH_15_8), "a product one above the target is not");
    product[7] = 0;
    product[1] = WORTH_15_8.w[1] - 1;
    check(at_most(product, WORTH_15_8), "a product below the target is worth it");
    for (int i = 0; i < 8; i++) { product[i] = WORTH_25.w[i]; }
    check(at_most(product, WORTH_25) && at_most(product, WORTH_15_8), "2^231 is worth 25 and 15.8");
    product[0] = 0x00000081;
    check(!at_most(product, WORTH_25), "above 2^231 is not worth 25");
}

// ─── Path requests (§10.2) ──────────────────────────────────────────────────

// What a 1.6.2 node with default settings takes, as §10.2 says: 64 bytes,
// byte 48 C1, and a stamp worth 15.8 over destination hash and tag.
static bool stock_takes(const Bytes& data) {
    if (data.size() != STAMPED_PATH_REQUEST_SIZE || data[PATH_REQUEST_SIZE] != MARKER) { return false; }
    Bytes material = join({slice(data, 0, 16), slice(data, 32, 16)});
    return worth(material.data(), material.size(), data.data() + 50, WORTH_15_8);
}

static void path_request_stamp(const Json& v) {
    const Json& pr = v["path_request_stamp"];
    Bytes destination = hex(pr["destination_hash"].string);
    Bytes identity = hex(pr["node_identity_hash"].string);
    Bytes tag = hex(pr["tag"].string);
    Bytes stamp = hex(pr["stamp"].string);
    Bytes weak = hex(pr["weak_stamp"].string);

    Bytes material(PATH_REQUEST_MATERIAL_SIZE);
    path_request_material(destination.data(), tag.data(), material.data());
    check(material == hex(pr["material"].string), "path request material is destination hash then tag");

    check(product_of(material, stamp) == hex(pr["product"].string), "path request product is SHA-256(material || stamp)");
    check(worth(material.data(), material.size(), stamp.data(), WORTH_15_8), "the vectors' path request stamp is worth 15.8");
    check(product_of(material, weak) == hex(pr["weak_product"].string), "weak product is SHA-256(material || weak stamp)");
    check(!worth(material.data(), material.size(), weak.data(), WORTH_15_8), "the weak stamp is not worth 15.8");

    Bytes extension(PATH_REQUEST_EXTENSION_SIZE);
    path_request_extension(stamp.data(), extension.data());
    Bytes data = join({destination, identity, tag, extension});

    bool saw_stamped = false;
    for (const Json& request : pr["requests"].items) {
        const std::string& name = request["case"].string;
        Bytes case_data = hex(request["data"].string);
        Bytes raw = hex(request["raw"].string);
        bool takes = request["stock_1_6_2_takes_it"].boolean;

        // header type 1, broadcast, plain, data; 0 hops; path.request; no context
        Bytes header = join({{0x08, 0x00}, hex(pr["path_request_destination"].string), {0x00}});
        check(raw == join({header, case_data}), name + ": raw packet is header, destination, context, data");
        check(stock_takes(case_data) == takes, name + ": taken by 1.6.2 matches the vectors");

        bool counts = path_request_stamped(case_data.data(), case_data.size());
        bool expected = name == "stamped" || name == "relayed" || name == "weak" || name == "other-tag";
        check(counts == expected, name + ": counts as stamped when 64 bytes with C1 00 at 48");

        if (name == "stamped") {
            saw_stamped = true;
            check(case_data == data, "stamped request is destination, identity, tag, C1 00, stamp");
            check(case_data.size() == STAMPED_PATH_REQUEST_SIZE, "a stamped request is 64 bytes");
        }
        if (name == "relayed") {
            check(slice(case_data, 48, 16) == extension && slice(case_data, 32, 16) == tag,
                  "relayed request keeps tag and extension under another identity");
        }
        if (name == "unstamped") {
            check(case_data == join({destination, identity, tag}), "unstamped request is the first 48 bytes");
        }
    }
    check(saw_stamped, "the vectors have a stamped case");

    Bytes short_request = slice(data, 0, 63);
    Bytes long_request = join({data, {0x00}});
    check(!path_request_stamped(short_request.data(), short_request.size()), "63 bytes does not count as stamped");
    check(!path_request_stamped(long_request.data(), long_request.size()), "65 bytes does not count as stamped");
}

// ─── Announces (§10.3) ──────────────────────────────────────────────────────

static void announce_stamp(const Json& v) {
    const Json& an = v["announce_stamp"];
    for (const Json& destination : an["destinations"].items) {
        const std::string& name = destination["destination"].string;
        Bytes hash = hex(destination["destination_hash"].string);
        Bytes name_hash = hex(destination["name_hash"].string);
        Bytes stamp = hex(destination["stamp"].string);
        Bytes material = hex(destination["material"].string);

        check(material.size() == ANNOUNCE_MATERIAL_SIZE, name + ": material is 90 bytes");
        check(product_of(material, stamp) == hex(destination["product"].string), name + ": product is SHA-256(material || stamp)");
        check(worth(material.data(), material.size(), stamp.data(), WORTH_25), name + ": stamp is worth 25");

        Bytes extension(ANNOUNCE_EXTENSION_SIZE);
        announce_extension(stamp.data(), extension.data());
        check(extension == hex(destination["extension"].string), name + ": extension is C1 00, stamp, 00 00");

        for (const Json& packet : destination["packets"].items) {
            const std::string what = name + " " + packet["case"].string;
            Bytes raw = hex(packet["raw"].string);
            // flags, hops, destination hash, context, then the announce:
            // public key, name hash, random hash, signature, app data
            check(slice(raw, 2, 16) == hash, what + ": destination hash after flags and hops");
            check(raw.size() > 18 && raw[18] == (packet["path_response"].boolean ? 0x0B : 0x00),
                  what + ": context says whether it is a path response");
            Bytes public_key = slice(raw, 19, PUBLIC_KEY_SIZE);
            Bytes announced_name_hash = slice(raw, 19 + 64, NAME_HASH_SIZE);
            check(announced_name_hash == name_hash, what + ": name hash after the public key");

            Bytes built(ANNOUNCE_MATERIAL_SIZE);
            announce_material(hash.data(), public_key.data(), name_hash.data(), built.data());
            check(built == material, what + ": material is destination hash, public key, name hash");

            Bytes app_data = slice(raw, 19 + 64 + 10 + 10 + 64, raw.size());
            Bytes given = hex(packet["app_data_given"].string);
            if (packet["stock_1_6_2_takes_it"].boolean) {
                check(app_data == join({given, extension}), what + ": app data is what was given, then the extension");
            }
            else {
                check(app_data == given, what + ": an unstamped announce carries the app data alone");
            }
        }
    }
}

// ─── Search ─────────────────────────────────────────────────────────────────

static void search_finds(const Bytes& material, const Bytes& known, const Target& target, const std::string& what) {
    Search search;
    Bytes start = stamp_before(known, 1000);
    check(search.begin(material.data(), material.size(), start.data(), target), what + ": search begins");
    bool found = search.run(2000);
    check(found, what + ": search counting up to a known stamp finds one");
    Bytes stamp(search.stamp(), search.stamp() + STAMP_SIZE);
    check(worth(material.data(), material.size(), stamp.data(), target), what + ": what the search finds is worth the target");
    check(search.tries() <= 1001, what + ": found by the known stamp at the latest");
    if (stamp == known) {
        check(search.tries() == 1001, what + ": the known stamp is the 1001st try");
    }
}

static void searches(const Json& v) {
    const Json& pr = v["path_request_stamp"];
    search_finds(hex(pr["material"].string), hex(pr["stamp"].string), WORTH_15_8, "path request");
    for (const Json& destination : v["announce_stamp"]["destinations"].items) {
        search_finds(hex(destination["material"].string), hex(destination["stamp"].string), WORTH_25,
                     destination["destination"].string);
    }

    // A whole search for 15.8 from a fixed start, checked by hashing in one
    // piece rather than from the midstate.
    Bytes material = hex(pr["material"].string);
    Bytes start(STAMP_SIZE, 0x00);
    Search search;
    search.begin(material.data(), material.size(), start.data(), WORTH_15_8);
    bool found = false;
    for (int i = 0; i < 64 && !found; i++) { found = search.run(65536); }
    check(found, "a search for 15.8 finds a stamp within 4 million tries");
    Bytes first(search.stamp(), search.stamp() + STAMP_SIZE);
    check(worth(material.data(), material.size(), first.data(), WORTH_15_8), "the stamp it finds is worth 15.8");
    uint64_t tries = search.tries();

    // It goes on from the stamp after the one it found.
    found = false;
    for (int i = 0; i < 64 && !found; i++) { found = search.run(65536); }
    Bytes second(search.stamp(), search.stamp() + STAMP_SIZE);
    check(found && second != first && search.tries() > tries, "a second run finds the next stamp");
    check(worth(material.data(), material.size(), second.data(), WORTH_15_8), "the next stamp is worth 15.8 too");

    Bytes too_long(MAX_MATERIAL_SIZE + 1, 0x00);
    check(!search.begin(too_long.data(), too_long.size(), start.data(), WORTH_15_8), "material over 90 bytes is refused");
}

// SHA-256 of the empty string and of "abc", and a message that pads into a
// second block (FIPS 180-4 examples).
static void sha256_known_answers() {
    uint8_t out[32];
    sha256(nullptr, 0, out);
    check(Bytes(out, out + 32) == hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "SHA-256 of nothing");
    const char* abc = "abc";
    sha256((const uint8_t*)abc, 3, out);
    check(Bytes(out, out + 32) == hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256 of abc");
    const char* two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256((const uint8_t*)two, 56, out);
    check(Bytes(out, out + 32) == hex("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "SHA-256 of 56 bytes");
}

int main() {
    Json vectors = load_vectors();
    sha256_known_answers();
    targets_match_the_vectors(vectors);
    worth_is_product_at_most_target();
    path_request_stamp(vectors);
    announce_stamp(vectors);
    searches(vectors);
    if (failures == 0) {
        std::printf("test_stamps: all passed\n");
        return 0;
    }
    std::fprintf(stderr, "test_stamps: %d failed\n", failures);
    return 1;
}
