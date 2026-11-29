// SRP6a challenge/proof smoke tests
#include <catch_amalgamated.hpp>
#include "auth/srp.hpp"
#include "auth/crypto.hpp"
#include "auth/big_num.hpp"

using wowee::auth::SRP;
using wowee::auth::Crypto;

// WoW 3.3.5a uses well-known SRP6a parameters.
// Generator g = 7, N = a large 32-byte safe prime.
// We use the canonical WoW values for integration-level tests.

static const std::vector<uint8_t> kWoWGenerator = { 7 };

// WoW's 32-byte large safe prime (little-endian)
static const std::vector<uint8_t> kWoWPrime = {
    0xB7, 0x9B, 0x3E, 0x2A, 0x87, 0x82, 0x3C, 0xAB,
    0x8F, 0x5E, 0xBF, 0xBF, 0x8E, 0xB1, 0x01, 0x08,
    0x53, 0x50, 0x06, 0x29, 0x8B, 0x5B, 0xAD, 0xBD,
    0x5B, 0x53, 0xE1, 0x89, 0x5E, 0x64, 0x4B, 0x89
};

TEST_CASE("SRP initialize stores credentials", "[srp]") {
    SRP srp;
    // Should not throw
    REQUIRE_NOTHROW(srp.initialize("TEST", "PASSWORD"));
}

TEST_CASE("SRP initializeWithHash accepts pre-computed hash", "[srp]") {
    // Pre-compute SHA1("TEST:PASSWORD")
    auto hash = Crypto::sha1(std::string("TEST:PASSWORD"));
    REQUIRE(hash.size() == 20);

    SRP srp;
    REQUIRE_NOTHROW(srp.initializeWithHash("TEST", hash));
}

TEST_CASE("SRP feed produces A and M1 of correct sizes", "[srp]") {
    SRP srp;
    srp.initialize("TEST", "PASSWORD");

    // Fabricate a server B (32 bytes, non-zero to avoid SRP abort)
    std::vector<uint8_t> B(32, 0);
    B[0] = 0x42; // Non-zero

    std::vector<uint8_t> salt(32, 0xAA);

    srp.feed(B, kWoWGenerator, kWoWPrime, salt);

    auto A = srp.getA();
    auto M1 = srp.getM1();
    auto K = srp.getSessionKey();

    // A should be 32 bytes (same size as N)
    REQUIRE(A.size() == 32);
    // M1 is SHA1 → 20 bytes
    REQUIRE(M1.size() == 20);
    // K is the interleaved session key → 40 bytes
    REQUIRE(K.size() == 40);
}

TEST_CASE("SRP A is non-zero", "[srp]") {
    SRP srp;
    srp.initialize("PLAYER", "SECRET");

    std::vector<uint8_t> B(32, 0);
    B[3] = 0x01;
    std::vector<uint8_t> salt(32, 0xBB);

    srp.feed(B, kWoWGenerator, kWoWPrime, salt);

    auto A = srp.getA();
    bool allZero = true;
    for (auto b : A) {
        if (b != 0) { allZero = false; break; }
    }
    REQUIRE_FALSE(allZero);
}

TEST_CASE("SRP different passwords produce different M1", "[srp]") {
    auto runSrp = [](const std::string& pass) {
        SRP srp;
        srp.initialize("TESTUSER", pass);
        std::vector<uint8_t> B(32, 0);
        B[0] = 0x11;
        std::vector<uint8_t> salt(32, 0xCC);
        srp.feed(B, kWoWGenerator, kWoWPrime, salt);
        return srp.getM1();
    };

    auto m1a = runSrp("PASSWORD1");
    auto m1b = runSrp("PASSWORD2");
    REQUIRE(m1a != m1b);
}

TEST_CASE("SRP verifyServerProof rejects wrong proof", "[srp]") {
    SRP srp;
    srp.initialize("TEST", "PASSWORD");

    std::vector<uint8_t> B(32, 0);
    B[0] = 0x55;
    std::vector<uint8_t> salt(32, 0xDD);

    srp.feed(B, kWoWGenerator, kWoWPrime, salt);

    // Random 20 bytes should not match the expected M2
    std::vector<uint8_t> fakeM2(20, 0xFF);
    REQUIRE_FALSE(srp.verifyServerProof(fakeM2));
}

TEST_CASE("SRP setUseHashedK changes behavior", "[srp]") {
    auto runWithHashedK = [](bool useHashed) {
        SRP srp;
        srp.setUseHashedK(useHashed);
        srp.initialize("TEST", "PASSWORD");
        std::vector<uint8_t> B(32, 0);
        B[0] = 0x22;
        std::vector<uint8_t> salt(32, 0xEE);
        srp.feed(B, kWoWGenerator, kWoWPrime, salt);
        return srp.getM1();
    };

    auto m1_default = runWithHashedK(false);
    auto m1_hashed = runWithHashedK(true);
    // Different k derivation → different M1
    REQUIRE(m1_default != m1_hashed);
}

// ---- T517: the realm's side of SRP6 as AzerothCore runs it (and 12340's
// 0x009a83e0 / 0x006cb7c0 compute it): A, B and the salt as fixed 32-byte
// little-endian arrays in u and M1, K by the interleave that skips S's low
// zero bytes. Written apart from SRP so the client is checked against it.
namespace {

using wowee::auth::BigNum;

std::vector<uint8_t> cat(std::initializer_list<const std::vector<uint8_t>*> parts) {
    std::vector<uint8_t> out;
    for (const auto* p : parts) out.insert(out.end(), p->begin(), p->end());
    return out;
}

// AzerothCore's SRP6::SHA1Interleave.
std::vector<uint8_t> realmInterleave(const std::vector<uint8_t>& S) {
    std::vector<uint8_t> buf0(16), buf1(16);
    for (size_t i = 0; i < 16; ++i) { buf0[i] = S[2 * i]; buf1[i] = S[2 * i + 1]; }
    size_t p = 0;
    while (p < 32 && !S[p]) ++p;
    if (p & 1) ++p;
    p /= 2;
    const auto h0 = Crypto::sha1(std::vector<uint8_t>(buf0.begin() + static_cast<long>(p), buf0.end()));
    const auto h1 = Crypto::sha1(std::vector<uint8_t>(buf1.begin() + static_cast<long>(p), buf1.end()));
    std::vector<uint8_t> K;
    for (size_t i = 0; i < 20; ++i) { K.push_back(h0[i]); K.push_back(h1[i]); }
    return K;
}

struct Realm {
    std::vector<uint8_t> salt;
    BigNum N{kWoWPrime, true}, g{kWoWGenerator, true}, v, b;
    std::vector<uint8_t> B32;
    Realm(std::vector<uint8_t> s, uint32_t bSeed) : salt(std::move(s)) {
        const auto inner = Crypto::sha1(std::string("BWUSER:BWPASS"));
        const auto x = BigNum(Crypto::sha1(cat({&salt, &inner})), true);
        v = g.modPow(x, N);
        b = BigNum(bSeed).add(BigNum(0x10001)).multiply(BigNum(2654435761u));
        B32 = BigNum(3).multiply(v).add(g.modPow(b, N)).mod(N).toArray(true, 32);
    }
    // S, K, M1 and M2 for the client's A.
    struct Answer { std::vector<uint8_t> S32, K, M1, M2; };
    Answer answer(const std::vector<uint8_t>& A32) const {
        const BigNum u(Crypto::sha1(cat({&A32, &B32})), true);
        const BigNum A(A32, true);
        Answer r;
        r.S32 = A.multiply(v.modPow(u, N)).mod(N).modPow(b, N).toArray(true, 32);
        r.K = realmInterleave(r.S32);
        auto hN = Crypto::sha1(kWoWPrime), hg = Crypto::sha1(kWoWGenerator);
        for (size_t i = 0; i < 20; ++i) hN[i] ^= hg[i];
        const auto hI = Crypto::sha1(std::string("BWUSER"));
        r.M1 = Crypto::sha1(cat({&hN, &hI, &salt, &A32, &B32, &r.K}));
        r.M2 = Crypto::sha1(cat({&A32, &r.M1, &r.K}));
        return r;
    }
};

// One login against the realm: whether the realm takes the client's proof
// and the client the realm's.
bool login(const Realm& realm, std::vector<uint8_t>* A_out = nullptr, std::vector<uint8_t>* S_out = nullptr) {
    SRP srp;
    srp.initialize("bwuser", "bwpass");
    srp.feed(realm.B32, kWoWGenerator, kWoWPrime, realm.salt);
    const auto A32 = srp.getA();
    const auto r = realm.answer(A32);
    if (A_out) *A_out = A32;
    if (S_out) *S_out = r.S32;
    return srp.getM1() == r.M1 && srp.verifyServerProof(r.M2) && srp.getSessionKey() == r.K;
}

}  // namespace

TEST_CASE("SRP K skips S's low zero bytes, one more when odd (T517)", "[srp]") {
    std::vector<uint8_t> S(32);
    for (size_t i = 0; i < 32; ++i) S[i] = static_cast<uint8_t>(0x21 + 7 * i);
    CHECK(SRP::interleaveSessionKey(S) == realmInterleave(S));
    for (size_t zeros : {1u, 2u, 3u, 4u, 5u}) {
        auto Z = S;
        for (size_t i = 0; i < zeros; ++i) Z[i] = 0;
        CHECK(SRP::interleaveSessionKey(Z) == realmInterleave(Z));
        CHECK(SRP::interleaveSessionKey(Z) != SRP::interleaveSessionKey(S));
    }
    // Three zeros: four bytes skipped, 14 per half.
    auto Z = S;
    Z[0] = Z[1] = Z[2] = 0;
    std::vector<uint8_t> even, odd;
    for (size_t i = 4; i < 32; i += 2) { even.push_back(Z[i]); odd.push_back(Z[i + 1]); }
    const auto h0 = Crypto::sha1(even), h1 = Crypto::sha1(odd);
    const auto K = SRP::interleaveSessionKey(Z);
    REQUIRE(K.size() == 40);
    CHECK((K[0] == h0[0] && K[1] == h1[0] && K[38] == h0[19] && K[39] == h1[19]));
}

TEST_CASE("SRP proofs hold with a short B, A, salt or S (T517)", "[srp]") {
    std::vector<uint8_t> salt(32);
    for (size_t i = 0; i < 32; ++i) salt[i] = static_cast<uint8_t>(0x5A ^ (i * 13));
    CHECK(login(Realm(salt, 1)));

    // A salt whose top byte is 0.
    auto shortSalt = salt;
    shortSalt[31] = 0;
    shortSalt[30] = 0;
    CHECK(login(Realm(shortSalt, 2)));

    // A realm B with a zero top byte (1 in 256 seeds).
    bool shortB = false;
    for (uint32_t seed = 3; seed < 20000 && !shortB; ++seed) {
        Realm realm(salt, seed);
        if (realm.B32[31] != 0) continue;
        shortB = true;
        CHECK(login(realm));
    }
    CHECK(shortB);

    // A client A with a zero top byte, and an S with a zero low byte.
    bool shortA = false, zeroS = false;
    const Realm realm(salt, 7);
    for (int i = 0; i < 20000 && !(shortA && zeroS); ++i) {
        std::vector<uint8_t> A, S;
        const bool ok = login(realm, &A, &S);
        if (A[31] == 0 && !shortA) { shortA = true; CHECK(ok); }
        if (S[0] == 0 && !zeroS) { zeroS = true; CHECK(ok); }
        if (!ok) { CHECK(ok); break; }
    }
    CHECK(shortA);
    CHECK(zeroS);
}
