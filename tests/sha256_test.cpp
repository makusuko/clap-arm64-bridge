/* SPDX-License-Identifier: LGPL-3.0-or-later
 * clap-arm64-bridge -- run aarch64 and armv7 VST2/CLAP plug-ins on a
 * foreign-arch host.
 *
 * SHA-256 self-test for src/host/sha256.h: FIPS 180-4 vectors, a
 * multi-block message, split updates, and (with a file argument) the
 * hex digest of that file for cross-checking against sha256sum.
 * Run: ./build/x86_64/sha256_test [FILE] */
#include "sha256.h"
#include <cstdio>
#include <cstring>

static int fails = 0;

static void vec(const char* msg, const char* want)
{
    cab_sha256::Ctx c;
    cab_sha256::init(c);
    cab_sha256::update(c, msg, std::strlen(msg));
    uint8_t d[32];
    char hex[65];
    cab_sha256::final(c, d);
    cab_sha256::hex(d, hex);
    if (std::strcmp(hex, want) != 0) {
        std::printf("FAIL '%s':\n got  %s\n want %s\n", msg, hex, want);
        fails++;
    } else {
        std::printf("PASS vector '%s'\n", msg);
    }
}

int main(int argc, char** argv)
{
    if (argc > 1) {
        char hex[65];
        if (!cab_sha256::file(argv[1], hex)) {
            std::printf("FAIL: cannot read %s\n", argv[1]);
            return 1;
        }
        std::printf("%s\n", hex);
        return 0;
    }
    vec("", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    vec("abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    vec("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    /* 1,000,000 'a': multi-block + 64-bit length encoding. */
    {
        cab_sha256::Ctx c;
        cab_sha256::init(c);
        char buf[1000];
        std::memset(buf, 'a', sizeof buf);
        for (int i = 0; i < 1000; i++)
            cab_sha256::update(c, buf, sizeof buf);
        uint8_t d[32];
        char hex[65];
        cab_sha256::final(c, d);
        cab_sha256::hex(d, hex);
        const char* want = "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
        if (std::strcmp(hex, want) != 0) {
            std::printf("FAIL 1M 'a':\n got  %s\n want %s\n", hex, want);
            fails++;
        } else {
            std::printf("PASS 1M 'a'\n");
        }
    }
    /* Split updates must equal one-shot. */
    {
        cab_sha256::Ctx c;
        cab_sha256::init(c);
        cab_sha256::update(c, "a", 1);
        cab_sha256::update(c, "bc", 2);
        uint8_t d[32];
        char hex[65];
        cab_sha256::final(c, d);
        cab_sha256::hex(d, hex);
        if (std::strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") != 0) {
            std::printf("FAIL split updates\n");
            fails++;
        } else {
            std::printf("PASS split updates\n");
        }
    }
    std::printf(fails ? "RESULT: FAILURES\n" : "RESULT: ALL PASS\n");
    return fails ? 1 : 0;
}
