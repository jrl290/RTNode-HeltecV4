// The vector file and the small helpers the stamp tests share.
// Reads tests/vectors/stamp_vectors.json from this file's folder.

#ifndef RTNODE_TEST_VECTORS_H
#define RTNODE_TEST_VECTORS_H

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

#endif
