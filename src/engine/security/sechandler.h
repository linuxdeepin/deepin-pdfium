// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#ifndef DPENG_SECHANDLER_H
#define DPENG_SECHANDLER_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "format/pdfvar.h"

namespace dpeng {

// PDF 标准安全处理器（ISO 32000-1 7.6.3）：校验口令，并按文档的加密参数加解密字符串与流。
// 覆盖 R2–R4（RC4 或 AES-128，逐对象派生密钥）与 R5/R6（AES-256，整份文档一把密钥）。
class SecurityHandler {
public:
    // 按加密字典建立，这时还没有校验口令。
    // 不是标准安全处理器、或版本超出支持范围（公钥证书、自定义过滤器）返回 nullptr
    static std::unique_ptr<SecurityHandler> open(const PdfDict &encrypt, const std::string &fileId);

    // 校验口令：用户口令、所有者口令都行；通过后文件密钥就绪。空串即"不带口令"
    bool unlock(const std::string &password);
    bool unlocked() const { return m_unlocked; }

    // 对象（对象号 num、代号 gen）里的字符串：就地解密 / 加密。字符串不加密时原样
    void decryptString(uint32_t num, uint16_t gen, std::string *bytes) const;
    void encryptString(uint32_t num, uint16_t gen, std::string *bytes) const;

    // 对象里的流数据：返回解密 / 加密后的字节。流不加密时就是输入的副本。
    // decryptStream 对不成块的密文（长度不是 16 的倍数、短于一个初始向量加一个块）返回空
    std::vector<uint8_t> decryptStream(uint32_t num, uint16_t gen, const uint8_t *data,
                                       size_t size) const;
    std::vector<uint8_t> encryptStream(uint32_t num, uint16_t gen, const uint8_t *data,
                                       size_t size) const;

    // 这个流是否在加密范围内：/EncryptMetadata 为假时，元数据流不加密
    bool streamEncrypted(const StreamPayload &stream) const;

    // 走一遍解析好的对象，解密其中所有字符串。签名字典的 /Contents 不动
    // （签名是对密文本身算的）；流的内容不在这里处理，读到时再解
    void decryptStrings(uint32_t num, uint16_t gen, PdfVar *v) const;

private:
    // 加密方法
    enum class Method {
        None, // /Identity：不加密
        Rc4,
        Aes2, // AES-128-CBC，逐对象派生 16 字节密钥
        Aes3, // AES-256-CBC，直接用文件密钥（32 字节）
    };

    // /CF 给出每个过滤器的方法；/StmF、/StrF 指定流与字符串各用哪个，缺省 Identity（不加密）。
    // V4 的过滤器是 V2（RC4）、AESV2，V5 的是 AESV3。指到的过滤器不认识时返回 false
    static bool cryptMethods(const PdfDict &encrypt, Method *stream, Method *string, int *keyLength);

    // 解密 / 加密一段数据（字符串与流共用）
    void crypt(Method method, uint32_t num, uint16_t gen, const uint8_t *in, size_t size,
               std::vector<uint8_t> &out, bool encrypt) const;
    // 逐对象的密钥（RC4 / AES-128）：MD5(文件密钥 + 对象号 + 代号 [+ "sAlT"]) 的前若干字节
    std::vector<uint8_t> objectKey(uint32_t num, uint16_t gen, bool salted) const;

    // R2–R4
    std::vector<uint8_t> legacyFileKey(const std::string &password, bool idTag) const;
    bool legacyUserPasswordOk(const std::string &password, const std::vector<uint8_t> &fileKey) const;
    bool legacyOwnerPasswordOk(const std::string &password);
    // R5 / R6
    std::vector<uint8_t> modernHash(const std::string &password, const uint8_t *salt,
                                    const uint8_t *userEntry) const;
    bool modernPasswordOk(const std::string &password, bool owner);
    // 去掉口令末尾的填充字节
    static std::string trimPassword(const std::vector<uint8_t> &padded);
    // 带填充的 32 字节口令
    static std::vector<uint8_t> padPassword(const std::string &password);

    int m_version = 0;    // /V
    int m_revision = 0;   // /R
    int m_keyLength = 5;  // 文件密钥长度（字节）；R5/R6 为 32
    int32_t m_permissions = 0;
    bool m_encryptMetadata = true;
    Method m_streamMethod = Method::None;
    Method m_stringMethod = Method::None;

    std::string m_fileId;   // 文件标识 /ID[0]：R2–R4 的密钥由它派生
    std::vector<uint8_t> m_ownerEntry, m_userEntry;       // /O、/U
    std::vector<uint8_t> m_ownerKey, m_userKey, m_perms;  // /OE、/UE、/Perms（R5/R6）
    std::vector<uint8_t> m_fileKey;                       // 校验通过后的文件密钥
    bool m_unlocked = false;
};

} // namespace dpeng

#endif // DPENG_SECHANDLER_H
