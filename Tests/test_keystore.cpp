/**
 * @file test_keystore.cpp
 * @brief Host tests for the real KeyStore page validation (Main/core/KeyStore.hpp).
 *
 * readSecret() dereferences fixed flash addresses, so the tests drive
 * KeyStore::parsePage() — the exact function readPage() delegates to.
 */
#include <gtest/gtest.h>
#include <cstring>
#include "../Targets/stm32f103ze/Main/core/KeyStore.hpp"

using arcana::crypto::KeyPage;
using arcana::crypto::KeyStore;

static KeyPage makeValidPage() {
    KeyPage p;
    std::memset(&p, 0xFF, sizeof(p));
    p.magic = KeyStore::MAGIC;
    p.version = 1;
    p.keyLen = 32;
    p.flags = KeyStore::FLAG_PROVISIONED;
    for (int i = 0; i < 32; ++i) p.secret[i] = (uint8_t)(0xA0 + i);
    p.timestamp = 1700000000u;
    p.serial = 42u;
    p.crc32 = ~arcana::crc32(0xFFFFFFFF, reinterpret_cast<const uint8_t*>(&p), 48);
    return p;
}

TEST(KeyStore, ValidPageYieldsSecret) {
    KeyPage p = makeValidPage();
    uint8_t out[32] = {0};
    ASSERT_TRUE(KeyStore::parsePage(&p, out));
    EXPECT_EQ(0, std::memcmp(out, p.secret, 32));
}

static void expectRejected(KeyPage p) {
    uint8_t out[32];
    std::memset(out, 0x5A, sizeof(out));
    EXPECT_FALSE(KeyStore::parsePage(&p, out));
    for (uint8_t b : out) EXPECT_EQ(0x5A, b);  // untouched on failure
}

TEST(KeyStore, ErasedFlashRejected) {
    KeyPage p;
    std::memset(&p, 0xFF, sizeof(p));
    expectRejected(p);
}

TEST(KeyStore, WrongVersionOrLengthRejected) {
    KeyPage a = makeValidPage(); a.version = 2; expectRejected(a);
    KeyPage b = makeValidPage(); b.keyLen = 16; expectRejected(b);
}

TEST(KeyStore, UnprovisionedFlagRejected) {
    KeyPage p = makeValidPage();
    p.flags = 0;
    p.crc32 = ~arcana::crc32(0xFFFFFFFF, reinterpret_cast<const uint8_t*>(&p), 48);
    expectRejected(p);
}

TEST(KeyStore, CorruptedSecretFailsCrc) {
    KeyPage p = makeValidPage();
    p.secret[5] ^= 0x01;
    expectRejected(p);
}
