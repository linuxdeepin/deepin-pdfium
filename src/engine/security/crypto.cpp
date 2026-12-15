// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "crypto.h"

#include <algorithm>

#include <openssl/evp.h>
#include <openssl/rand.h>

namespace dpeng {

namespace {

const EVP_MD *mdOf(HashKind kind)
{
    switch (kind) {
    case HashKind::Md5:
        return EVP_md5();
    case HashKind::Sha256:
        return EVP_sha256();
    case HashKind::Sha384:
        return EVP_sha384();
    case HashKind::Sha512:
        return EVP_sha512();
    }
    return nullptr;
}

} // namespace

struct Hasher::Impl {
    EVP_MD_CTX *ctx = nullptr;
};

std::vector<uint8_t> digest(HashKind kind, const uint8_t *data, size_t size)
{
    Hasher h(kind);
    if (size)
        h.update(data, size);
    return h.finish();
}

Hasher::Hasher(HashKind kind) : m_impl(new Impl)
{
    m_impl->ctx = EVP_MD_CTX_new();
    if (!m_impl->ctx || EVP_DigestInit_ex(m_impl->ctx, mdOf(kind), nullptr) != 1) {
        if (m_impl->ctx) {
            EVP_MD_CTX_free(m_impl->ctx);
            m_impl->ctx = nullptr;
        }
    }
}

Hasher::~Hasher()
{
    if (m_impl->ctx)
        EVP_MD_CTX_free(m_impl->ctx);
    delete m_impl;
}

void Hasher::update(const uint8_t *data, size_t size)
{
    if (m_impl->ctx && size)
        EVP_DigestUpdate(m_impl->ctx, data, size);
}

std::vector<uint8_t> Hasher::finish()
{
    std::vector<uint8_t> out;
    if (!m_impl->ctx)
        return out;
    unsigned char buf[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (EVP_DigestFinal_ex(m_impl->ctx, buf, &len) == 1)
        out.assign(buf, buf + len);
    return out;
}

void Rc4::init(const uint8_t *key, size_t keySize)
{
    for (int k = 0; k < 256; ++k)
        s[k] = static_cast<uint8_t>(k);
    uint8_t j = 0;
    for (int k = 0; k < 256; ++k) {
        j = static_cast<uint8_t>(j + s[k] + (keySize ? key[k % keySize] : 0));
        std::swap(s[k], s[j]);
    }
    i = j = 0;
}

void Rc4::process(const uint8_t *in, uint8_t *out, size_t size)
{
    uint8_t a = i, b = j;
    for (size_t n = 0; n < size; ++n) {
        a = static_cast<uint8_t>(a + 1);
        b = static_cast<uint8_t>(b + s[a]);
        std::swap(s[a], s[b]);
        out[n] = static_cast<uint8_t>(in[n] ^ s[static_cast<uint8_t>(s[a] + s[b])]);
    }
    i = a;
    j = b;
}

std::vector<uint8_t> aesCbcEncrypt(const std::vector<uint8_t> &key, const std::vector<uint8_t> &iv,
                                   const uint8_t *in, size_t size)
{
    std::vector<uint8_t> out;
    const EVP_CIPHER *cipher = key.size() == 16 ? EVP_aes_128_cbc()
                              : key.size() == 24 ? EVP_aes_192_cbc()
                              : key.size() == 32 ? EVP_aes_256_cbc() : nullptr;
    if (!cipher || iv.size() != 16)
        return out;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return out;
    // PKCS#7 填充由 OpenSSL 完成（空串也会补一个整块）
    out.resize(size + 16);
    int len1 = 0, len2 = 0;
    const bool ok = EVP_EncryptInit_ex(ctx, cipher, nullptr, key.data(), iv.data()) == 1
                    && EVP_EncryptUpdate(ctx, out.data(), &len1, in, static_cast<int>(size)) == 1
                    && EVP_EncryptFinal_ex(ctx, out.data() + len1, &len2) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        out.clear();
    else
        out.resize(static_cast<size_t>(len1 + len2));
    return out;
}

bool aesCbcDecrypt(const std::vector<uint8_t> &key, const std::vector<uint8_t> &iv,
                   const uint8_t *in, size_t size, std::vector<uint8_t> &out)
{
    out.clear();
    const EVP_CIPHER *cipher = key.size() == 16 ? EVP_aes_128_cbc()
                              : key.size() == 24 ? EVP_aes_192_cbc()
                              : key.size() == 32 ? EVP_aes_256_cbc() : nullptr;
    if (!cipher || iv.size() != 16 || size == 0 || size % 16 != 0)
        return false;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return false;
    std::vector<uint8_t> plain(size + 16);
    int len1 = 0, len2 = 0;
    bool ok = EVP_DecryptInit_ex(ctx, cipher, nullptr, key.data(), iv.data()) == 1
              && EVP_DecryptUpdate(ctx, plain.data(), &len1, in, static_cast<int>(size)) == 1
              && EVP_DecryptFinal_ex(ctx, plain.data() + len1, &len2) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        return false; // 填充不合法：密钥不对
    out.assign(plain.data(), plain.data() + len1 + len2);
    return true;
}

std::vector<uint8_t> aesCbcBlocks(const std::vector<uint8_t> &key, const std::vector<uint8_t> &iv,
                                  const uint8_t *in, size_t size, bool encrypt)
{
    std::vector<uint8_t> out;
    const EVP_CIPHER *cipher = key.size() == 16 ? EVP_aes_128_cbc()
                              : key.size() == 24 ? EVP_aes_192_cbc()
                              : key.size() == 32 ? EVP_aes_256_cbc() : nullptr;
    if (!cipher || iv.size() != 16 || size == 0 || size % 16 != 0)
        return out;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        return out;
    // 关掉 OpenSSL 自带的填充，块对齐的数据原样过
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    out.resize(size + 16);
    int len = 0;
    bool ok = (encrypt ? EVP_EncryptInit_ex(ctx, cipher, nullptr, key.data(), iv.data())
                       : EVP_DecryptInit_ex(ctx, cipher, nullptr, key.data(), iv.data()))
                 == 1;
    if (ok)
        ok = (encrypt ? EVP_EncryptUpdate(ctx, out.data(), &len, in, static_cast<int>(size))
                      : EVP_DecryptUpdate(ctx, out.data(), &len, in, static_cast<int>(size)))
              == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        out.clear();
    else
        out.resize(static_cast<size_t>(len));
    return out;
}

void randomBytes(uint8_t *out, size_t size)
{
    if (RAND_bytes(out, static_cast<int>(size)) != 1) {
        // 随机源不可用时退化成一个确定的序列，至少不让保存失败
        uint8_t x = 0xA5;
        for (size_t i = 0; i < size; ++i) {
            x = static_cast<uint8_t>(x * 29 + static_cast<uint8_t>(i));
            out[i] = x;
        }
    }
}

} // namespace dpeng
