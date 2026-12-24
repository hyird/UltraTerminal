#include <array>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "modules/identity/security.protocol.h"
#include "modules/tokens/token.service.h"

using namespace ultraterimal::server;
namespace {
void checkTokenAllowlist() {
    AuthenticatedToken token;
    if (!normalizeTokenDeviceIds(token.deviceIds) || !token.allowsDevice("any")) {
        throw std::runtime_error("Empty allowlist must leave device grant checks unrestricted");
    }
    // 512 * 127 ASCII bytes and 511 commas fill TEXT exactly.
    const std::string suffix(123, 'd');
    for (int i = 1511; i >= 1000; --i) {
        token.deviceIds.push_back(std::to_string(i) + suffix);
    }
    token.deviceIds.push_back("1000" + suffix);
    if (!normalizeTokenDeviceIds(token.deviceIds) || token.deviceIds.size() != 512 || !token.allowsDevice("1000" + suffix) || !token.allowsDevice("1511" + suffix) || token.allowsDevice("1512" + suffix)) {
        throw std::runtime_error("Exact-fit device allowlist lost a device or widened permissions");
    }
    token.deviceIds.back().push_back('x');
    if (normalizeTokenDeviceIds(token.deviceIds)) {
        throw std::runtime_error("Overlong CSV accepted");
    }
    for (const auto& invalid : std::vector<std::string>{"", "a,b", "a b", std::string("a\0b", 3), std::string(129, 'a')}) {
        token.deviceIds = {"valid", invalid};
        if (normalizeTokenDeviceIds(token.deviceIds)) {
            throw std::runtime_error("Invalid allowlist identifier accepted");
        }
    }
}
} // namespace

int main() {
    try {
        const std::string secret = "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ";
        const std::array<std::pair<std::int64_t, std::string_view>, 6> vectors{{{59, "287082"}, {1111111109, "081804"}, {1111111111, "050471"}, {1234567890, "005924"}, {2000000000, "279037"}, {20000000000, "353130"}}};
        for (const auto& [time, expected] : vectors) {
            if (totpCode(secret, time / 30) != expected || verifyTotp(secret, expected, time, -1) != time / 30 || verifyTotp(secret, expected, time, time / 30)) {
                throw std::runtime_error("RFC 6238 or replay check failed");
            }
        }
        if (verifyTotp(secret, "12345", 59, -1) || verifyTotp(secret, "abcdef", 59, -1) || verifyTotp(secret, "287082", 180, -1)) {
            throw std::runtime_error("Invalid TOTP accepted");
        }
        for (int i = 0; i < 128; ++i) {
            const auto password = generateResetPassword();
            if (password.size() != 24 || password.find_first_of("iIl1o0O") != std::string::npos || password.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") != std::string::npos) {
                throw std::runtime_error("Invalid reset password alphabet or length");
            }
        }
        const auto generated = newTotpSecret();
        if (generated.size() != 32 || !verifyTotp(generated, totpCode(generated, 100), 3000, -1)) {
            throw std::runtime_error("Generated TOTP invalid");
        }
        const std::string key(64, 'a');
        const auto ciphertext = sealSecret(key, "totp:alice", secret);
        if (openSecret(key, "totp:alice", ciphertext) != secret || ciphertext == sealSecret(key, "totp:alice", secret)) {
            throw std::runtime_error("Secret roundtrip or nonce failed");
        }
        const auto rejects = [&](std::string_view owner, std::string_view encrypted) {
            try {
                (void)openSecret(key, owner, encrypted);
                return false;
            } catch (const std::exception&) {
                return true;
            }
        };
        auto tampered = ciphertext;
        tampered.back() = tampered.back() == 'a' ? 'b' : 'a';
        if (!rejects("totp:bob", ciphertext) || !rejects("totp:alice", tampered) || !rejects("totp:alice", "v1:aa")) {
            throw std::runtime_error("Secret authentication failed");
        }
        checkTokenAllowlist();
        std::cout << "TOTP RFC vectors, replay limits, secret encryption, tamper and token allowlist checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
