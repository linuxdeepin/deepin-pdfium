// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "sechandler.h"

#include <algorithm>
#include <cstring>

#include "format/pdfvar.h"
#include "security/crypto.h"

namespace dpeng {

namespace {

// 口令不足 32 字节时在后面补的这一串（ISO 32000-1 7.6.3.3）
const uint8_t kPadding[32] = {0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41, 0x64, 0x00, 0x4E,
                              0x56, 0xFF, 0xFA, 0x01, 0x08, 0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68,
                              0x3E, 0x80, 0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A};

// RC4 连用 20 轮：第 i 轮的密钥是文件密钥的每个字节异或 i（i 从 19 递减到 0）
void rc4Rounds(const std::vector<uint8_t> &key, const uint8_t *data, size_t size,
               std::vector<uint8_t> &out)
{
    out.assign(data, data + size);
    std::vector<uint8_t> round(key.size());
    for (int i = 19; i >= 0; --i) {
        for (size_t j = 0; j < key.size(); ++j)
            round[j] = static_cast<uint8_t>(key[j] ^ i);
        Rc4 rc;
        rc.init(round.data(), round.size());
        rc.process(out.data(), out.data(), out.size());
    }
}

void appendU32(std::vector<uint8_t> &out, uint32_t v)
{
    for (int b = 0; b < 4; ++b)
        out.push_back(static_cast<uint8_t>(v >> (8 * b))); // 小端
}

bool isAscii(const std::string &s)
{
    for (unsigned char c : s) {
        if (c >= 0x80)
            return false;
    }
    return true;
}

// UTF-8 → Latin-1 字节。有超出 0xFF 的字符或序列不完整时返回空（这种口令没法按 Latin-1 存）
std::vector<uint8_t> utf8ToLatin1(const std::string &s)
{
    std::vector<uint8_t> out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        int extra = 0;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else {
            return std::vector<uint8_t>();
        }
        for (int k = 0; k < extra; ++k) {
            if (i + 1 >= s.size())
                return std::vector<uint8_t>();
            const unsigned char d = static_cast<unsigned char>(s[++i]);
            if ((d & 0xC0) != 0x80)
                return std::vector<uint8_t>();
            cp = (cp << 6) | (d & 0x3F);
        }
        ++i;
        if (cp > 0xFF)
            return std::vector<uint8_t>();
        out.push_back(static_cast<uint8_t>(cp));
    }
    return out;
}

// Latin-1 → UTF-8
std::string latin1ToUtf8(const std::string &s)
{
    std::string out;
    for (unsigned char c : s) {
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::vector<uint8_t> bytesOf(const PdfDict &d, const char *key)
{
    const PdfVar *v = dictGet(&d, key);
    const ByteStr *s = v ? varAsStr(*v) : nullptr;
    if (!s)
        return std::vector<uint8_t>();
    return std::vector<uint8_t>(s->bytes.begin(), s->bytes.end());
}

bool equalsPrefix(const std::vector<uint8_t> &a, const uint8_t *b, size_t n)
{
    return a.size() >= n && std::memcmp(a.data(), b, n) == 0;
}

// 签名字典：/Type /Sig 或 /FT /Sig。它的 /Contents 是对密文本身算出的签名，不能解密
bool isSignatureDict(const PdfDict &d)
{
    for (const char *key : {"Type", "FT"}) {
        const std::string *name = dictNameText(&d, key);
        if (name && *name == "Sig")
            return true;
    }
    return false;
}

} // namespace

// ---------- 建立 ----------

// /CF 给出每个过滤器的方法；/StmF、/StrF 指定流与字符串各用哪个，缺省 Identity（不加密）。
// V4 的过滤器是 V2（RC4）、AESV2，V5 的是 AESV3。指到的过滤器不认识时返回 false
bool SecurityHandler::cryptMethods(const PdfDict &encrypt, Method *stream, Method *string, int *keyLength)
{
    const PdfDict *cf = nullptr;
    if (const PdfVar *cfv = dictGet(&encrypt, "CF"))
        cf = varAsDict(*cfv);
    auto methodFor = [&](const char *which, Method *method) -> bool {
        std::string name = "Identity";
        if (const PdfVar *v = dictGet(&encrypt, which)) {
            const PdfName *n = varAsName(*v);
            if (!n)
                return false;
            name = n->text;
        }
        *method = Method::None;
        if (name == "Identity")
            return true;
        const PdfVar *fv = cf ? cf->find(name) : nullptr;
        const PdfDict *f = fv ? varAsDict(*fv) : nullptr;
        if (!f)
            return false;
        const std::string *cfm = dictNameText(f, "CFM");
        if (!cfm || *cfm == "None")
            return true;
        if (*cfm == "AESV3") {
            *method = Method::Aes3;
            *keyLength = 32;
            return true;
        }
        int bits = static_cast<int>(dictInteger(f, "Length", 0));
        if (bits <= 0)
            bits = static_cast<int>(dictInteger(&encrypt, "Length", 128));
        if (bits < 40)
            bits *= 8; // 有的生成工具把长度按字节写
        if (*cfm == "V2") {
            *method = Method::Rc4;
            *keyLength = std::clamp(bits / 8, 5, 16);
            return true;
        }
        if (*cfm == "AESV2") {
            *method = Method::Aes2;
            *keyLength = 16;
            return true;
        }
        return false;
    };
    return methodFor("StmF", stream) && methodFor("StrF", string);
}


std::unique_ptr<SecurityHandler> SecurityHandler::open(const PdfDict &encrypt, const std::string &fileId)
{
    const std::string *filter = dictNameText(&encrypt, "Filter");
    if (filter && *filter != "Standard")
        return nullptr; // 公钥等非标准安全处理器
    std::unique_ptr<SecurityHandler> h(new SecurityHandler());
    h->m_version = static_cast<int>(dictInteger(&encrypt, "V", 0));
    h->m_revision = static_cast<int>(dictInteger(&encrypt, "R", 0));
    if (h->m_version < 1 || h->m_version > 5 || h->m_revision < 2 || h->m_revision > 6)
        return nullptr;
    h->m_permissions = static_cast<int32_t>(dictInteger(&encrypt, "P", -1));
    if (const PdfVar *em = dictGet(&encrypt, "EncryptMetadata")) {
        if (auto b = std::get_if<bool>(em))
            h->m_encryptMetadata = *b;
        else if (auto n = std::get_if<int64_t>(em))
            h->m_encryptMetadata = *n != 0;
    }
    h->m_fileId = fileId;
    h->m_ownerEntry = bytesOf(encrypt, "O");
    h->m_userEntry = bytesOf(encrypt, "U");

    if (h->m_revision >= 5) {
        // AES-256：/O、/U 各 48 字节（32 字节摘要 + 8 字节校验盐 + 8 字节密钥盐）
        if (h->m_ownerEntry.size() < 48 || h->m_userEntry.size() < 48)
            return nullptr;
        h->m_ownerKey = bytesOf(encrypt, "OE");
        h->m_userKey = bytesOf(encrypt, "UE");
        h->m_perms = bytesOf(encrypt, "Perms");
        if (h->m_ownerKey.size() < 32 || h->m_userKey.size() < 32 || h->m_perms.size() < 16)
            return nullptr;
        // 流与字符串按 /StmF、/StrF 各用各的过滤器：AESV3，或 Identity（只加密了附件之类的，
        // 页面内容是明文）
        if (!cryptMethods(encrypt, &h->m_streamMethod, &h->m_stringMethod, &h->m_keyLength))
            return nullptr;
        return h;
    }

    if (h->m_ownerEntry.size() < 32 || h->m_userEntry.size() < 16)
        return nullptr;
    if (h->m_version >= 4) {
        if (!cryptMethods(encrypt, &h->m_streamMethod, &h->m_stringMethod, &h->m_keyLength))
            return nullptr;
    } else {
        h->m_streamMethod = Method::Rc4;
        h->m_stringMethod = Method::Rc4;
        h->m_keyLength = h->m_version == 1 ? 5
                                           : static_cast<int>(std::clamp(dictInteger(&encrypt, "Length", 40) / 8,
                                                                         int64_t(5), int64_t(16)));
    }
    return h;
}

// ---------- 口令校验 ----------

std::vector<uint8_t> SecurityHandler::padPassword(const std::string &password)
{
    // 口令后面接填充串的开头部分（不是从口令长度处开始的那段），凑满 32 字节
    std::vector<uint8_t> out(32);
    const size_t len = std::min(password.size(), size_t(32));
    std::memcpy(out.data(), password.data(), len);
    std::memcpy(out.data() + len, kPadding, 32 - len);
    return out;
}

std::vector<uint8_t> SecurityHandler::legacyFileKey(const std::string &password, bool idTag) const
{
    std::vector<uint8_t> buf = padPassword(password);
    buf.insert(buf.end(), m_ownerEntry.begin(), m_ownerEntry.begin() + 32);
    appendU32(buf, static_cast<uint32_t>(m_permissions));
    buf.insert(buf.end(), m_fileId.begin(), m_fileId.end());
    if (idTag)
        appendU32(buf, 0xFFFFFFFFu); // R3 起、元数据不加密时以 4 个 0xFF 结尾
    std::vector<uint8_t> d = digest(HashKind::Md5, buf);
    const size_t n = std::min<size_t>(m_keyLength, d.size());
    if (m_revision >= 3) {
        for (int i = 0; i < 50; ++i)
            d = digest(HashKind::Md5, d.data(), n); // 每轮只散列前 n 字节
    }
    d.resize(m_keyLength, 0);
    return d;
}

bool SecurityHandler::legacyUserPasswordOk(const std::string &password,
                                           const std::vector<uint8_t> &fileKey) const
{
    if (m_revision == 2) {
        std::vector<uint8_t> expect(kPadding, kPadding + 32);
        Rc4 rc;
        rc.init(fileKey.data(), fileKey.size());
        rc.process(expect.data(), expect.data(), expect.size());
        return expect == m_userEntry || equalsPrefix(expect, m_userEntry.data(), 16);
    }
    // R3/R4：把 /U 的前 32 字节逐轮解回，应得到 MD5(填充串 + 文件标识)
    std::vector<uint8_t> test;
    rc4Rounds(fileKey, m_userEntry.data(), std::min<size_t>(32, m_userEntry.size()), test);
    std::vector<uint8_t> buf(kPadding, kPadding + 32);
    buf.insert(buf.end(), m_fileId.begin(), m_fileId.end());
    const std::vector<uint8_t> expect = digest(HashKind::Md5, buf);
    return equalsPrefix(test, expect.data(), 16);
}

bool SecurityHandler::legacyOwnerPasswordOk(const std::string &password)
{
    std::vector<uint8_t> d = digest(HashKind::Md5, padPassword(password));
    if (m_revision >= 3) {
        for (int i = 0; i < 50; ++i)
            d = digest(HashKind::Md5, d);
    }
    const std::vector<uint8_t> key(d.begin(), d.begin() + std::min<size_t>(m_keyLength, d.size()));
    std::vector<uint8_t> user;
    if (m_revision == 2) {
        user.assign(m_ownerEntry.begin(), m_ownerEntry.begin() + 32);
        Rc4 rc;
        rc.init(key.data(), key.size());
        rc.process(user.data(), user.data(), user.size());
    } else {
        rc4Rounds(key, m_ownerEntry.data(), 32, user);
    }
    // 解出来的是带填充的用户口令
    std::string userPw = trimPassword(user);
    const bool tag = m_revision >= 3 && !m_encryptMetadata;
    for (bool idTag : {tag, !tag}) {
        const std::vector<uint8_t> fileKey = legacyFileKey(userPw, idTag);
        if (legacyUserPasswordOk(userPw, fileKey)) {
            m_fileKey = fileKey;
            return true;
        }
    }
    return false;
}

std::string SecurityHandler::trimPassword(const std::vector<uint8_t> &padded)
{
    size_t len = std::min<size_t>(32, padded.size());
    while (len && kPadding[len - 1] == padded[len - 1])
        --len;
    return std::string(padded.begin(), padded.begin() + static_cast<std::ptrdiff_t>(len));
}

std::vector<uint8_t> SecurityHandler::modernHash(const std::string &password, const uint8_t *salt,
                                                 const uint8_t *userEntry) const
{
    // 输入：口令 + 盐（8 字节）[+ 48 字节的 /U，校验所有者口令时]
    std::vector<uint8_t> input(password.begin(), password.end());
    input.insert(input.end(), salt, salt + 8);
    const size_t headLen = input.size();
    if (userEntry)
        input.insert(input.end(), userEntry, userEntry + 48);
    std::vector<uint8_t> k = digest(HashKind::Sha256, input);
    if (m_revision == 5)
        return std::vector<uint8_t>(k.begin(), k.begin() + 32);

    // R6：64 轮以上。每轮把（口令 + 上一轮摘要 [+ /U]）重复 64 遍，用摘要的前 16 字节做密钥、
    // 接着 16 字节做初始向量做 AES-128-CBC；再按密文前 16 字节作为大整数除 3 的余数挑下一种摘要。
    // 满 64 轮后，末轮密文的最后一个字节还决定要不要继续（防并行加速的伸缩轮数）
    const std::vector<uint8_t> tail(input.begin() + static_cast<std::ptrdiff_t>(headLen),
                                    input.end());
    uint8_t lastByte = 0;
    for (int round = 0; round < 64 || round < lastByte + 32; ++round) {
        std::vector<uint8_t> block;
        block.reserve(64 * (password.size() + k.size() + tail.size()));
        for (int j = 0; j < 64; ++j) {
            block.insert(block.end(), password.begin(), password.end());
            block.insert(block.end(), k.begin(), k.end());
            block.insert(block.end(), tail.begin(), tail.end());
        }
        const std::vector<uint8_t> key(k.begin(), k.begin() + 16), iv(k.begin() + 16, k.begin() + 32);
        const std::vector<uint8_t> e = aesCbcBlocks(key, iv, block.data(), block.size(), true);
        if (e.empty())
            break;
        int mod = 0;
        for (int b = 0; b < 16; ++b)
            mod = (mod * 256 + e[static_cast<size_t>(b)]) % 3;
        k = digest(mod == 0 ? HashKind::Sha256 : mod == 1 ? HashKind::Sha384 : HashKind::Sha512, e);
        lastByte = e.back();
    }
    k.resize(32);
    return k;
}

bool SecurityHandler::modernPasswordOk(const std::string &password, bool owner)
{
    const std::vector<uint8_t> &entry = owner ? m_ownerEntry : m_userEntry;
    const uint8_t *userEntry = owner ? m_userEntry.data() : nullptr;
    if (modernHash(password, entry.data() + 32, userEntry) != std::vector<uint8_t>(entry.begin(), entry.begin() + 32))
        return false;
    // 文件密钥：用密钥盐再散列一次，作 AES-256 的密钥解开 /OE 或 /UE（零初始向量）
    const std::vector<uint8_t> keyHash = modernHash(password, entry.data() + 40, userEntry);
    const std::vector<uint8_t> &wrapped = owner ? m_ownerKey : m_userKey;
    const std::vector<uint8_t> iv(16, 0);
    const std::vector<uint8_t> key = aesCbcBlocks(keyHash, iv, wrapped.data(), 32, false);
    if (key.size() != 32)
        return false;
    // /Perms：用它解出来应是 'T'/'F','a','d','b' 加小端的 /P——密钥对不对的第二道校验
    // （第 8 个字节在元数据加密时可以是 'T'）
    const std::vector<uint8_t> perms = aesCbcBlocks(key, iv, m_perms.data(), 16, false);
    if (perms.size() != 16 || perms[9] != 'a' || perms[10] != 'd' || perms[11] != 'b')
        return false;
    if (perms[8] != 'F' && !m_encryptMetadata)
        return false;
    uint32_t p = 0;
    for (int b = 0; b < 4; ++b)
        p |= static_cast<uint32_t>(perms[static_cast<size_t>(b)]) << (8 * b);
    if (static_cast<int32_t>(p) != m_permissions)
        return false;
    m_fileKey = key;
    return true;
}

bool SecurityHandler::unlock(const std::string &password)
{
    m_unlocked = false;
    auto attempt = [&](const std::string &pw) {
        if (m_revision >= 5) {
            if (!pw.empty() && modernPasswordOk(pw, true))
                return true;
            return modernPasswordOk(pw, false);
        }
        if (!pw.empty() && legacyOwnerPasswordOk(pw))
            return true;
        const bool tag = m_revision >= 3 && !m_encryptMetadata;
        for (bool idTag : {tag, !tag}) {
            const std::vector<uint8_t> key = legacyFileKey(pw, idTag);
            if (legacyUserPasswordOk(pw, key)) {
                m_fileKey = key;
                return true;
            }
        }
        return false;
    };
    if (attempt(password)) {
        m_unlocked = true;
        return true;
    }
    // 阅读器给的是 UTF-8 口令；R2–R4 的文档按 Latin-1 存，R5/R6 按 UTF-8 存。
    // 带多字节字符的口令按另一种理解再试一次：旧文档把 UTF-8 字节当成 Latin-1 字符，
    // 新文档把 Latin-1 字符当成 UTF-8 的字节序列
    if (!isAscii(password)) {
        std::string converted;
        if (m_revision >= 5) {
            converted = latin1ToUtf8(password);
        } else {
            const std::vector<uint8_t> latin = utf8ToLatin1(password);
            converted.assign(latin.begin(), latin.end());
        }
        if (!converted.empty() && attempt(converted)) {
            m_unlocked = true;
            return true;
        }
    }
    // 流和字符串都不加密（只加密了附件之类）：页面内容本来就是明文，不要求口令。
    // poppler 和 PDFium 对这种文档任何口令都放行（pypdf 生成的 encrypted-attachment.pdf：
    // 口令条目对不上空口令，旧库照样直接打开）
    if (m_streamMethod == Method::None && m_stringMethod == Method::None) {
        m_unlocked = true;
        return true;
    }
    return false;
}

// ---------- 加解密 ----------

std::vector<uint8_t> SecurityHandler::objectKey(uint32_t num, uint16_t gen, bool salted) const
{
    std::vector<uint8_t> buf = m_fileKey;
    buf.resize(static_cast<size_t>(m_keyLength), 0);
    buf.push_back(static_cast<uint8_t>(num));
    buf.push_back(static_cast<uint8_t>(num >> 8));
    buf.push_back(static_cast<uint8_t>(num >> 16));
    buf.push_back(static_cast<uint8_t>(gen));
    buf.push_back(static_cast<uint8_t>(gen >> 8));
    if (salted)
        buf.insert(buf.end(), {0x73, 0x41, 0x6C, 0x54}); // "sAlT"
    const std::vector<uint8_t> d = digest(HashKind::Md5, buf);
    return std::vector<uint8_t>(d.begin(), d.begin() + std::min<size_t>(m_keyLength + 5, d.size()));
}

void SecurityHandler::crypt(Method method, uint32_t num, uint16_t gen, const uint8_t *in, size_t size,
                            std::vector<uint8_t> &out, bool encrypt) const
{
    out.clear();
    if (method == Method::None) {
        out.assign(in, in + size);
        return;
    }
    if (method == Method::Rc4) {
        const std::vector<uint8_t> key = objectKey(num, gen, false);
        Rc4 rc;
        rc.init(key.data(), key.size());
        out.assign(in, in + size);
        rc.process(out.data(), out.data(), out.size());
        return;
    }
    // AES-CBC：密文以 16 字节初始向量开头，末块带 PKCS#7 填充
    std::vector<uint8_t> key, iv(16);
    if (method == Method::Aes3) {
        key = m_fileKey;
    } else {
        key = objectKey(num, gen, true);
        key.resize(16);
    }
    if (encrypt) {
        randomBytes(iv.data(), iv.size());
        out = aesCbcEncrypt(key, iv, in, size);
        out.insert(out.begin(), iv.begin(), iv.end());
        return;
    }
    if (size < 32 || size % 16 != 0)
        return; // 不是一个初始向量加至少一个块：留空
    std::copy(in, in + 16, iv.begin());
    out = aesCbcBlocks(key, iv, in + 16, size - 16, false);
    if (out.empty())
        return;
    const uint8_t pad = out.back();
    if (pad >= 1 && pad <= 16)
        out.resize(out.size() - pad);
}

void SecurityHandler::decryptString(uint32_t num, uint16_t gen, std::string *bytes) const
{
    std::vector<uint8_t> out;
    crypt(m_stringMethod, num, gen, reinterpret_cast<const uint8_t *>(bytes->data()), bytes->size(), out,
          false);
    bytes->assign(out.begin(), out.end());
}

void SecurityHandler::encryptString(uint32_t num, uint16_t gen, std::string *bytes) const
{
    std::vector<uint8_t> out;
    crypt(m_stringMethod, num, gen, reinterpret_cast<const uint8_t *>(bytes->data()), bytes->size(), out,
          true);
    bytes->assign(out.begin(), out.end());
}

std::vector<uint8_t> SecurityHandler::decryptStream(uint32_t num, uint16_t gen, const uint8_t *data,
                                                    size_t size) const
{
    std::vector<uint8_t> out;
    crypt(m_streamMethod, num, gen, data, size, out, false);
    return out;
}

std::vector<uint8_t> SecurityHandler::encryptStream(uint32_t num, uint16_t gen, const uint8_t *data,
                                                    size_t size) const
{
    std::vector<uint8_t> out;
    crypt(m_streamMethod, num, gen, data, size, out, true);
    return out;
}

bool SecurityHandler::streamEncrypted(const StreamPayload &stream) const
{
    if (m_encryptMetadata)
        return true;
    const std::string *type = dictNameText(&stream.dict, "Type");
    return !(type && *type == "Metadata");
}

void SecurityHandler::decryptStrings(uint32_t num, uint16_t gen, PdfVar *v) const
{
    if (!v)
        return;
    if (auto *s = std::get_if<ByteStr>(v)) {
        if (!s->bytes.empty() && m_stringMethod != Method::None)
            decryptString(num, gen, &s->bytes);
        return;
    }
    if (auto *arr = std::get_if<std::shared_ptr<PdfArray>>(v)) {
        for (PdfVar &item : (*arr)->items)
            decryptStrings(num, gen, &item);
        return;
    }
    if (auto *dict = std::get_if<std::shared_ptr<PdfDict>>(v)) {
        const bool signature = isSignatureDict(**dict);
        for (auto &kv : (*dict)->entries) {
            if (signature && kv.first == "Contents")
                continue;
            decryptStrings(num, gen, &kv.second);
        }
    }
}

} // namespace dpeng
