// shadingway/pipeline/sha256.cpp

#include "../pch.h"
#include "sha256.h"

#include <Windows.h>
#include <bcrypt.h>
#include <cstdio>

#pragma comment(lib, "bcrypt.lib")

namespace shadingway::pipeline {

Sha256Digest sha256(const uint8_t* data, std::size_t size) {
    Sha256Digest digest{};

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return digest;
    }

    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(::BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        ::BCryptCloseAlgorithmProvider(alg, 0);
        return digest;
    }

    // BCryptHashData expects PUCHAR pBuffer + ULONG cbBuffer; cast carefully.
    ::BCryptHashData(hash,
                     reinterpret_cast<PUCHAR>(const_cast<uint8_t*>(data)),
                     static_cast<ULONG>(size),
                     0);
    ::BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);

    ::BCryptDestroyHash(hash);
    ::BCryptCloseAlgorithmProvider(alg, 0);
    return digest;
}

std::string to_hex(const Sha256Digest& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(digest.size() * 2, '\0');
    for (std::size_t i = 0; i < digest.size(); ++i) {
        out[i * 2 + 0] = kHex[(digest[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[(digest[i] >> 0) & 0xF];
    }
    return out;
}

bool from_hex(const std::string& hex, Sha256Digest& out) {
    if (hex.size() != out.size() * 2) return false;
    auto decode = [](char c, uint8_t& v) -> bool {
        if (c >= '0' && c <= '9') { v = static_cast<uint8_t>(c - '0'); return true; }
        if (c >= 'a' && c <= 'f') { v = static_cast<uint8_t>(c - 'a' + 10); return true; }
        if (c >= 'A' && c <= 'F') { v = static_cast<uint8_t>(c - 'A' + 10); return true; }
        return false;
    };
    for (std::size_t i = 0; i < out.size(); ++i) {
        uint8_t hi = 0, lo = 0;
        if (!decode(hex[i * 2 + 0], hi)) return false;
        if (!decode(hex[i * 2 + 1], lo)) return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

} // namespace shadingway::pipeline
