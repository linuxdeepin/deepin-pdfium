// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_CRYPTO_H
#define DPENG_CRYPTO_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace dpeng {

// 标准安全处理器用到的密码学原语：摘要与 AES 走 OpenSSL，RC4 流密码很短，自己实现
// （OpenSSL 3 把 RC4 放进了默认不加载的 legacy provider）。

enum class HashKind {
    Md5,
    Sha256,
    Sha384,
    Sha512,
};

// 一次性摘要
std::vector<uint8_t> digest(HashKind kind, const uint8_t *data, size_t size);
inline std::vector<uint8_t> digest(HashKind kind, const std::vector<uint8_t> &data)
{
    return digest(kind, data.data(), data.size());
}

// 增量摘要：把若干段数据依次喂进去，最后取结果
class Hasher {
public:
    explicit Hasher(HashKind kind);
    ~Hasher();
    Hasher(const Hasher &) = delete;
    Hasher &operator=(const Hasher &) = delete;

    void update(const uint8_t *data, size_t size);
    void update(const std::vector<uint8_t> &data) { update(data.data(), data.size()); }
    std::vector<uint8_t> finish();

private:
    struct Impl;
    Impl *m_impl;
};

// RC4 流密码：init 排好状态后，process 可以分多次调用（状态接着上次走）。
// 就地加解密同一个缓冲区也可以（in == out）
struct Rc4 {
    uint8_t s[256];
    uint8_t i = 0, j = 0;

    void init(const uint8_t *key, size_t keySize);
    void process(const uint8_t *in, uint8_t *out, size_t size);
};

// AES-CBC（PKCS#7 填充）。key 长度决定 128 / 192 / 256 位；iv 16 字节。
// encrypt 输出密文，decrypt 在填充不合法时返回 false（out 为空）
std::vector<uint8_t> aesCbcEncrypt(const std::vector<uint8_t> &key, const std::vector<uint8_t> &iv,
                                   const uint8_t *in, size_t size);
bool aesCbcDecrypt(const std::vector<uint8_t> &key, const std::vector<uint8_t> &iv,
                   const uint8_t *in, size_t size, std::vector<uint8_t> &out);

// 整块的 AES-CBC（不补填充、不去填充）：size 必须是 16 的倍数。R5/R6 的密钥与 /Perms 用它
std::vector<uint8_t> aesCbcBlocks(const std::vector<uint8_t> &key, const std::vector<uint8_t> &iv,
                                  const uint8_t *in, size_t size, bool encrypt);

// 随机字节（加密时用作初始向量）
void randomBytes(uint8_t *out, size_t size);

} // namespace dpeng

#endif // DPENG_CRYPTO_H
