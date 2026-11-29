#include "auth/srp.hpp"
#include "auth/crypto.hpp"
#include "core/logger.hpp"
#include <algorithm>
#include <cctype>
#include <sstream>
#include <iomanip>

namespace wowee {
namespace auth {

SRP::SRP() : k(K_VALUE) {
    LOG_DEBUG("SRP instance created");
}

void SRP::initialize(const std::string& username, const std::string& password) {
    LOG_DEBUG("Initializing SRP");

    // Store credentials for later use
    stored_username = username;
    stored_password = password;
    stored_auth_hash.clear();

    initialized = true;
    LOG_DEBUG("SRP initialized");
}

void SRP::initializeWithHash(const std::string& username, const std::vector<uint8_t>& authHash) {
    LOG_DEBUG("Initializing SRP with a pre-computed hash");

    stored_username = username;
    stored_password.clear();
    stored_auth_hash = authHash;

    initialized = true;
    LOG_DEBUG("SRP initialized with hash");
}

void SRP::feed(const std::vector<uint8_t>& B_bytes,
               const std::vector<uint8_t>& g_bytes,
               const std::vector<uint8_t>& N_bytes,
               const std::vector<uint8_t>& salt_bytes) {

    if (!initialized) {
        LOG_ERROR("SRP not initialized! Call initialize() first.");
        return;
    }

    LOG_DEBUG("Feeding SRP challenge data");
    LOG_DEBUG("  B size: ", B_bytes.size(), " bytes");
    LOG_DEBUG("  g size: ", g_bytes.size(), " bytes");
    LOG_DEBUG("  N size: ", N_bytes.size(), " bytes");
    LOG_DEBUG("  salt size: ", salt_bytes.size(), " bytes");

    // Store server values (all little-endian)
    this->B = BigNum(B_bytes, true);
    this->g = BigNum(g_bytes, true);
    this->N = BigNum(N_bytes, true);
    this->s = BigNum(salt_bytes, true);
    N_wire = N_bytes;
    g_wire = g_bytes;
    s_wire = salt_bytes;
    B_wire = B_bytes;

    if (useHashedK_) {
        // k = H(N | g) (SRP-6a style)
        std::vector<uint8_t> Ng;
        Ng.insert(Ng.end(), N_bytes.begin(), N_bytes.end());
        Ng.insert(Ng.end(), g_bytes.begin(), g_bytes.end());
        std::vector<uint8_t> k_bytes = Crypto::sha1(Ng);
        k = BigNum(k_bytes, !hashBigEndian_);
        LOG_DEBUG("Using hashed SRP multiplier k=H(N|g)");
    } else {
        k = BigNum(K_VALUE);
    }

    LOG_DEBUG("SRP challenge data loaded");

    // Now compute everything in sequence

    // 1. Compute auth hash: H(I:P) - use stored hash if available
    std::vector<uint8_t> auth_hash = stored_auth_hash.empty()
        ? computeAuthHash(stored_username, stored_password)
        : stored_auth_hash;

    // 2. Compute x = H(s | H(I:P))
    std::vector<uint8_t> x_input;
    x_input.insert(x_input.end(), salt_bytes.begin(), salt_bytes.end());
    x_input.insert(x_input.end(), auth_hash.begin(), auth_hash.end());
    std::vector<uint8_t> x_bytes = Crypto::sha1(x_input);
    x = BigNum(x_bytes, !hashBigEndian_);
    LOG_DEBUG("Computed x (salted password hash)");

    // 3. Generate client ephemeral (a, A)
    computeClientEphemeral();

    // 4. Compute session key (S, K)
    computeSessionKey();

    // 5. Compute proofs (M1, M2)
    computeProofs(stored_username);

    // Credentials are no longer needed - zero and release them so they don't
    // linger in process memory longer than necessary.
    clearCredentials();

    // Sizes only - no key material in the log.
    LOG_INFO("SRP ready: s_nat=", s.toArray(true).size(), " A_nat=", A.toArray(true).size(),
             " B_nat=", B.toArray(true).size(), " S_nat=", S.toArray(true).size());
}

std::vector<uint8_t> SRP::computeAuthHash(const std::string& username,
                                           const std::string& password) const {
    // Convert to uppercase (WoW requirement)
    std::string upperUser = username;
    std::string upperPass = password;
    auto toUpper = [](unsigned char c) { return static_cast<char>(std::toupper(c)); };
    std::transform(upperUser.begin(), upperUser.end(), upperUser.begin(), toUpper);
    std::transform(upperPass.begin(), upperPass.end(), upperPass.begin(), toUpper);

    // H(I:P)
    std::string combined = upperUser + ":" + upperPass;
    return Crypto::sha1(combined);
}

void SRP::computeClientEphemeral() {
    LOG_DEBUG("Computing client ephemeral");

    // Generate random private ephemeral a (19 bytes = 152 bits).
    // WoW SRP-6a requires A != 0 mod N; in practice this almost never fails
    // (probability ≈ 2^-152), but we retry to be safe. 100 attempts is far more
    // than needed - if it fails, the RNG is broken.
    static constexpr int kMaxEphemeralAttempts = 100;
    static constexpr int kEphemeralBytes = 19; // 152 bits - matches Blizzard client
    int attempts = 0;
    while (attempts < kMaxEphemeralAttempts) {
        a = BigNum::fromRandom(kEphemeralBytes);

        // A = g^a mod N
        A = g.modPow(a, N);

        // Ensure A is not zero
        if (!A.mod(N).isZero()) {
            LOG_DEBUG("Generated valid client ephemeral after ", attempts + 1, " attempts");
            break;
        }
        attempts++;
    }

    if (attempts >= kMaxEphemeralAttempts) {
        LOG_ERROR("Failed to generate valid client ephemeral after ", kMaxEphemeralAttempts, " attempts!");
    }
}

void SRP::computeSessionKey() {
    LOG_DEBUG("Computing session key");

    // u = H(A | B) (0x009a83e0): A as 32 little-endian bytes, its zero high
    // bytes kept (0x009a8b00), and B as the packet's 32 bytes. Hashed at
    // their natural sizes, a B or A with a zero top byte (1 in 256) gave a
    // u - and so a proof - the realm refuses (T517).
    std::vector<uint8_t> A_bytes_u = A.toArray(true, 32);
    const std::vector<uint8_t>& B_bytes_u = B_wire;

    std::vector<uint8_t> AB;
    AB.insert(AB.end(), A_bytes_u.begin(), A_bytes_u.end());
    AB.insert(AB.end(), B_bytes_u.begin(), B_bytes_u.end());

    std::vector<uint8_t> u_bytes = Crypto::sha1(AB);
    u = BigNum(u_bytes, !hashBigEndian_);

    LOG_DEBUG("Scrambler u calculated");

    // Compute session key: S = (B - kg^x)^(a + ux) mod N

    // Step 1: kg^x mod N
    BigNum gx = g.modPow(x, N);
    BigNum kgx = k.multiply(gx);

    // Step 2: B - kg^x (add k*N first to prevent negative result)
    BigNum kN = k.multiply(N);
    BigNum diff = B.add(kN).subtract(kgx);

    // Step 3: a + ux
    BigNum ux = u.multiply(x);
    BigNum aux = a.add(ux);

    // Step 4: (B + kN - kg^x)^(a + ux) mod N
    S = diff.modPow(aux, N);

    LOG_DEBUG("Session key S calculated");

    K = interleaveSessionKey(S.toArray(true, 32));

    LOG_DEBUG("Interleaved session key K created (", K.size(), " bytes)");
}

void SRP::computeProofs(const std::string& username) {
    LOG_DEBUG("Computing authentication proofs");

    // Convert username to uppercase
    std::string upperUser = username;
    std::transform(upperUser.begin(), upperUser.end(), upperUser.begin(), ::toupper);

    // H(N) and H(g) over the packet's bytes at the packet's lengths.
    const std::vector<uint8_t>& N_bytes = N_wire;
    const std::vector<uint8_t>& g_bytes = g_wire;

    std::vector<uint8_t> N_hash = Crypto::sha1(N_bytes);
    std::vector<uint8_t> g_hash = Crypto::sha1(g_bytes);

    // XOR them: H(N) ^ H(g)
    std::vector<uint8_t> Ng_xor(20);
    for (size_t i = 0; i < 20; ++i) {
        Ng_xor[i] = N_hash[i] ^ g_hash[i];
    }

    // Compute H(username)
    std::vector<uint8_t> user_hash = Crypto::sha1(upperUser);

    // salt and B as the packet's 32 bytes, A as 32 (0x009a83e0; T517).
    std::vector<uint8_t> A_bytes = A.toArray(true, 32);
    const std::vector<uint8_t>& B_bytes = B_wire;
    const std::vector<uint8_t>& s_bytes = s_wire;

    // M1 = H( H(N)^H(g) | H(I) | s | A | B | K )
    std::vector<uint8_t> M1_input;
    M1_input.insert(M1_input.end(), Ng_xor.begin(), Ng_xor.end());
    M1_input.insert(M1_input.end(), user_hash.begin(), user_hash.end());
    M1_input.insert(M1_input.end(), s_bytes.begin(), s_bytes.end());
    M1_input.insert(M1_input.end(), A_bytes.begin(), A_bytes.end());
    M1_input.insert(M1_input.end(), B_bytes.begin(), B_bytes.end());
    M1_input.insert(M1_input.end(), K.begin(), K.end());

    M1 = Crypto::sha1(M1_input);

    LOG_DEBUG("Client proof M1 calculated (", M1.size(), " bytes)");
    LOG_DEBUG("  M1 hash input sizes: Ng_xor=20 user=20 s=", s_bytes.size(),
              " A=", A_bytes.size(), " B=", B_bytes.size(), " K=", K.size());

    // M2 = H( A | M1 | K )
    std::vector<uint8_t> M2_input;
    M2_input.insert(M2_input.end(), A_bytes.begin(), A_bytes.end());
    M2_input.insert(M2_input.end(), M1.begin(), M1.end());
    M2_input.insert(M2_input.end(), K.begin(), K.end());

    M2 = Crypto::sha1(M2_input);

    LOG_DEBUG("Expected server proof M2 calculated (", M2.size(), " bytes)");
}

std::vector<uint8_t> SRP::interleaveSessionKey(const std::vector<uint8_t>& S32) {
    size_t p = 0, len = S32.size();
    while (len && S32[p] == 0) { ++p; --len; }
    if (len & 1) { ++p; --len; }
    std::vector<uint8_t> even, odd;
    even.reserve(len / 2);
    odd.reserve(len / 2);
    for (size_t i = 0; i < len / 2; ++i) {
        even.push_back(S32[p + 2 * i]);
        odd.push_back(S32[p + 2 * i + 1]);
    }
    const std::vector<uint8_t> h0 = Crypto::sha1(even);
    const std::vector<uint8_t> h1 = Crypto::sha1(odd);
    std::vector<uint8_t> K;
    K.reserve(40);
    for (size_t i = 0; i < 20; ++i) {
        K.push_back(h0[i]);
        K.push_back(h1[i]);
    }
    return K;
}

std::vector<uint8_t> SRP::getA() const {
    if (A.isZero()) {
        LOG_WARNING("Client ephemeral A not yet computed!");
    }
    return A.toArray(true, 32);  // 32 bytes, little-endian
}

std::vector<uint8_t> SRP::getM1() const {
    if (M1.empty()) {
        LOG_WARNING("Client proof M1 not yet computed!");
    }
    return M1;
}

bool SRP::verifyServerProof(const std::vector<uint8_t>& serverM2) const {
    if (M2.empty()) {
        LOG_ERROR("Expected server proof M2 not computed!");
        return false;
    }

    if (serverM2.size() != M2.size()) {
        LOG_ERROR("Server proof size mismatch: ", serverM2.size(), " vs ", M2.size());
        return false;
    }

    bool match = std::equal(M2.begin(), M2.end(), serverM2.begin());

    if (match) {
        LOG_INFO("Server proof verified successfully!");
    } else {
        LOG_ERROR("Server proof verification FAILED!");
    }

    return match;
}

std::vector<uint8_t> SRP::getSessionKey() const {
    if (K.empty()) {
        LOG_WARNING("Session key K not yet computed!");
    }
    return K;
}

void SRP::clearCredentials() {
    // Overwrite plaintext password bytes before releasing storage so that a
    // heap dump / core file doesn't leak the user's credentials.  This is
    // not a guarantee against a privileged attacker with live memory access,
    // but it removes the most common exposure vector.
    if (!stored_password.empty()) {
        volatile char* p = const_cast<volatile char*>(stored_password.data());
        for (size_t i = 0; i < stored_password.size(); ++i)
            p[i] = '\0';
        stored_password.clear();
        stored_password.shrink_to_fit();
    }
    if (!stored_auth_hash.empty()) {
        volatile uint8_t* h = const_cast<volatile uint8_t*>(stored_auth_hash.data());
        for (size_t i = 0; i < stored_auth_hash.size(); ++i)
            h[i] = 0;
        stored_auth_hash.clear();
        stored_auth_hash.shrink_to_fit();
    }
}

} // namespace auth
} // namespace wowee
