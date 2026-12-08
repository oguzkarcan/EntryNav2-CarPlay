#include "carplay/platform/lockdown_openssl.hpp"

#include <cstring>

#ifndef _WIN32
#include <dlfcn.h>
#endif

#include "carplay/airplay_crypto.hpp"
#include "carplay/platform/log.hpp"

namespace carplay {
namespace platform {

namespace {

const char kTag[] = "lockdown-ssl";

static const int kSslErrorNone = 0;
static const int kSslErrorWantRead = 2;
static const int kSslErrorWantWrite = 3;
static const int kSslErrorZeroReturn = 6;
static const int kSslCtrlMode = 33;
static const long kSslModeEnablePartialWrite = 0x00000001L;
static const long kSslModeAcceptMovingWriteBuffer = 0x00000002L;
static const size_t kMaxPendingPlaintextBytes = 1024U * 1024U;

static const char* const kCryptoSonames[] = {
    "libcrypto.so.1.0.0",
    "libcrypto.so.1.1",
    "libcrypto.so.3",
    "libcrypto.so"
};

static const char* const kSslSonames[] = {
    "libssl.so.1.0.0",
    "libssl.so.1.1",
    "libssl.so.3",
    "libssl.so"
};

#ifndef _WIN32
void* openFirstLibrary(const char* const* names, size_t count, std::string& err_out) {
    err_out.clear();
    for (size_t i = 0U; i < count; ++i) {
        ::dlerror();
        void* h = ::dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (h != NULL) {
            return h;
        }
        const char* e = ::dlerror();
        if (!err_out.empty()) {
            err_out += "; ";
        }
        err_out += std::string(names[i]) + ": " + (e != NULL ? e : "dlopen failed");
    }
    return NULL;
}

template <typename FnPtr>
bool loadSymbol(void* handle, const char* name, FnPtr& out, bool required, std::string& err) {
    ::dlerror();
    void* sym = ::dlsym(handle, name);
    const char* dlerr = ::dlerror();
    if (sym == NULL || dlerr != NULL) {
        out = NULL;
        if (required) {
            err = std::string("missing symbol ") + name;
            return false;
        }
        return true;
    }
    std::memcpy(&out, &sym, sizeof(out));
    return true;
}
#endif

int i2dHelper(int (*fn)(void*, unsigned char**), void* obj, std::vector<uint8_t>& out) {
    out.clear();
    const int n = fn(obj, NULL);
    if (n <= 0) {
        return -1;
    }
    out.resize(static_cast<size_t>(n));
    unsigned char* p = &out[0];
    const int n2 = fn(obj, &p);
    if (n2 <= 0) {
        out.clear();
        return -1;
    }
    out.resize(static_cast<size_t>(n2));
    return n2;
}

void wipeVec(std::vector<uint8_t>& v) {
    if (!v.empty()) {
        crypto::wipe(&v[0], v.size());
    }
    v.clear();
}

}  // namespace

struct OpenSslLockdownApi::Symbols {
    void* crypto_handle;
    void* ssl_handle;

    // libcrypto
    void* (*BN_new)(void);
    void (*BN_free)(void*);
    int (*BN_set_word)(void*, unsigned long);
    void* (*RSA_new)(void);
    void (*RSA_free)(void*);
    int (*RSA_generate_key_ex)(void*, int, void*, void*);
    int (*i2d_RSAPublicKey)(void*, unsigned char**);
    int (*i2d_RSAPrivateKey)(void*, unsigned char**);
    void* (*EVP_PKEY_new)(void);
    void (*EVP_PKEY_free)(void*);
    int (*EVP_PKEY_assign)(void*, int, void*);
    void* (*d2i_AutoPrivateKey)(void**, const unsigned char**, long);
    void* (*EVP_MD_CTX_new)(void);
    void (*EVP_MD_CTX_free)(void*);
    void* (*EVP_MD_CTX_create)(void);
    void (*EVP_MD_CTX_destroy)(void*);
    const void* (*EVP_sha256)(void);
    int (*EVP_DigestSignInit)(void*, void**, const void*, void*, void*);
    int (*EVP_DigestUpdate)(void*, const void*, size_t);
    int (*EVP_DigestSignFinal)(void*, unsigned char*, size_t*);
    const void* (*BIO_s_mem)(void);
    void* (*BIO_new)(const void*);
    void (*BIO_free)(void*);
    int (*BIO_read)(void*, void*, int);
    int (*BIO_write)(void*, const void*, int);
    size_t (*BIO_ctrl_pending)(void*);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_clear_error)(void);
    void (*ERR_error_string_n)(unsigned long, char*, size_t);
    void (*OPENSSL_add_all_algorithms_noconf)(void);

    // libssl
    int (*OPENSSL_init_ssl)(uint64_t, const void*);
    int (*SSL_library_init)(void);
    const void* (*TLS_client_method)(void);
    const void* (*TLSv1_2_client_method)(void);
    void* (*SSL_CTX_new)(const void*);
    void (*SSL_CTX_free)(void*);
    long (*SSL_CTX_ctrl)(void*, int, long, void*);
    void* (*SSL_new)(void*);
    void (*SSL_free)(void*);
    void (*SSL_set_bio)(void*, void*, void*);
    void (*SSL_set_connect_state)(void*);
    int (*SSL_use_certificate_ASN1)(void*, const unsigned char*, int);
    int (*SSL_use_PrivateKey)(void*, void*);
    int (*SSL_do_handshake)(void*);
    int (*SSL_read)(void*, void*, int);
    int (*SSL_write)(void*, const void*, int);
    int (*SSL_get_error)(const void*, int);
    int (*SSL_shutdown)(void*);

    Symbols() { std::memset(this, 0, sizeof(*this)); }
};

OpenSslLockdownApi& OpenSslLockdownApi::instance() {
    static OpenSslLockdownApi inst;
    return inst;
}

OpenSslLockdownApi::OpenSslLockdownApi()
    : sym_(new Symbols()), attempted_(false), loaded_(false) {}

OpenSslLockdownApi::~OpenSslLockdownApi() {
#ifndef _WIN32
    if (sym_ != NULL) {
        if (sym_->ssl_handle != NULL) {
            ::dlclose(sym_->ssl_handle);
        }
        if (sym_->crypto_handle != NULL) {
            ::dlclose(sym_->crypto_handle);
        }
    }
#endif
    delete sym_;
    sym_ = NULL;
}

bool OpenSslLockdownApi::ensureLoaded(std::string* error_out) {
    if (attempted_) {
        if (!loaded_ && error_out != NULL) {
            *error_out = load_error_;
        }
        return loaded_;
    }
    attempted_ = true;

#ifdef _WIN32
    load_error_ = "dlopen OpenSSL unsupported on Windows";
    if (error_out != NULL) {
        *error_out = load_error_;
    }
    return false;
#else
    std::string err;
    void* crypto_handle_ = openFirstLibrary(
        kCryptoSonames, sizeof(kCryptoSonames) / sizeof(kCryptoSonames[0]), err);
    if (crypto_handle_ == NULL) {
        load_error_ = "failed to dlopen libcrypto: " + err;
        if (error_out != NULL) {
            *error_out = load_error_;
        }
        return false;
    }
    sym_->crypto_handle = crypto_handle_;

    void* ssl_handle_ = openFirstLibrary(
        kSslSonames, sizeof(kSslSonames) / sizeof(kSslSonames[0]), err);
    if (ssl_handle_ == NULL) {
        load_error_ = "failed to dlopen libssl: " + err;
        ::dlclose(crypto_handle_);
        sym_->crypto_handle = NULL;
        if (error_out != NULL) {
            *error_out = load_error_;
        }
        return false;
    }
    sym_->ssl_handle = ssl_handle_;

    bool ok = true;
    ok = ok && loadSymbol(crypto_handle_, "BN_new", sym_->BN_new, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BN_free", sym_->BN_free, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BN_set_word", sym_->BN_set_word, true, err);
    ok = ok && loadSymbol(crypto_handle_, "RSA_new", sym_->RSA_new, true, err);
    ok = ok && loadSymbol(crypto_handle_, "RSA_free", sym_->RSA_free, true, err);
    ok = ok && loadSymbol(crypto_handle_, "RSA_generate_key_ex", sym_->RSA_generate_key_ex, true, err);
    ok = ok && loadSymbol(crypto_handle_, "i2d_RSAPublicKey", sym_->i2d_RSAPublicKey, true, err);
    ok = ok && loadSymbol(crypto_handle_, "i2d_RSAPrivateKey", sym_->i2d_RSAPrivateKey, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_PKEY_new", sym_->EVP_PKEY_new, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_PKEY_free", sym_->EVP_PKEY_free, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_PKEY_assign", sym_->EVP_PKEY_assign, true, err);
    ok = ok && loadSymbol(crypto_handle_, "d2i_AutoPrivateKey", sym_->d2i_AutoPrivateKey, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_MD_CTX_new", sym_->EVP_MD_CTX_new, false, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_MD_CTX_free", sym_->EVP_MD_CTX_free, false, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_MD_CTX_create", sym_->EVP_MD_CTX_create, false, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_MD_CTX_destroy", sym_->EVP_MD_CTX_destroy, false, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_sha256", sym_->EVP_sha256, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_DigestSignInit", sym_->EVP_DigestSignInit, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_DigestUpdate", sym_->EVP_DigestUpdate, true, err);
    ok = ok && loadSymbol(crypto_handle_, "EVP_DigestSignFinal", sym_->EVP_DigestSignFinal, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BIO_s_mem", sym_->BIO_s_mem, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BIO_new", sym_->BIO_new, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BIO_free", sym_->BIO_free, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BIO_read", sym_->BIO_read, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BIO_write", sym_->BIO_write, true, err);
    ok = ok && loadSymbol(crypto_handle_, "BIO_ctrl_pending", sym_->BIO_ctrl_pending, true, err);
    ok = ok && loadSymbol(crypto_handle_, "ERR_get_error", sym_->ERR_get_error, true, err);
    ok = ok && loadSymbol(crypto_handle_, "ERR_clear_error", sym_->ERR_clear_error, true, err);
    ok = ok && loadSymbol(crypto_handle_, "ERR_error_string_n", sym_->ERR_error_string_n, true, err);
    ok = ok && loadSymbol(crypto_handle_, "OPENSSL_add_all_algorithms_noconf",
                          sym_->OPENSSL_add_all_algorithms_noconf, false, err);

    if (ok && ((sym_->EVP_MD_CTX_new == NULL || sym_->EVP_MD_CTX_free == NULL) &&
               (sym_->EVP_MD_CTX_create == NULL || sym_->EVP_MD_CTX_destroy == NULL))) {
        err = "missing EVP_MD_CTX_new/create symbols";
        ok = false;
    }

    ok = ok && loadSymbol(ssl_handle_, "OPENSSL_init_ssl", sym_->OPENSSL_init_ssl, false, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_library_init", sym_->SSL_library_init, false, err);
    ok = ok && loadSymbol(ssl_handle_, "TLS_client_method", sym_->TLS_client_method, false, err);
    ok = ok && loadSymbol(ssl_handle_, "TLSv1_2_client_method", sym_->TLSv1_2_client_method, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_CTX_new", sym_->SSL_CTX_new, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_CTX_free", sym_->SSL_CTX_free, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_CTX_ctrl", sym_->SSL_CTX_ctrl, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_new", sym_->SSL_new, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_free", sym_->SSL_free, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_set_bio", sym_->SSL_set_bio, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_set_connect_state", sym_->SSL_set_connect_state, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_use_certificate_ASN1", sym_->SSL_use_certificate_ASN1, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_use_PrivateKey", sym_->SSL_use_PrivateKey, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_do_handshake", sym_->SSL_do_handshake, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_read", sym_->SSL_read, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_write", sym_->SSL_write, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_get_error", sym_->SSL_get_error, true, err);
    ok = ok && loadSymbol(ssl_handle_, "SSL_shutdown", sym_->SSL_shutdown, true, err);

    if (!ok) {
        load_error_ = err;
        ::dlclose(ssl_handle_);
        ::dlclose(crypto_handle_);
        sym_->ssl_handle = NULL;
        sym_->crypto_handle = NULL;
        if (error_out != NULL) {
            *error_out = load_error_;
        }
        return false;
    }

    if (sym_->OPENSSL_init_ssl != NULL) {
        sym_->OPENSSL_init_ssl(0ULL, NULL);
    } else {
        if (sym_->SSL_library_init != NULL) {
            sym_->SSL_library_init();
        }
        if (sym_->OPENSSL_add_all_algorithms_noconf != NULL) {
            sym_->OPENSSL_add_all_algorithms_noconf();
        }
    }

    loaded_ = true;
    return true;
#endif
}

void OpenSslLockdownApi::clearOpenSslErrors() {
    if (loaded_ && sym_->ERR_clear_error != NULL) {
        sym_->ERR_clear_error();
    }
}

std::string OpenSslLockdownApi::lastOpenSslError() {
    if (!loaded_ || sym_->ERR_get_error == NULL || sym_->ERR_error_string_n == NULL) {
        return std::string();
    }
    std::string combined;
    for (int i = 0; i < 8; ++i) {
        const unsigned long code = sym_->ERR_get_error();
        if (code == 0UL) {
            break;
        }
        char buf[256];
        std::memset(buf, 0, sizeof(buf));
        sym_->ERR_error_string_n(code, buf, sizeof(buf));
        if (buf[0] != '\0') {
            if (!combined.empty()) {
                combined += "; ";
            }
            combined += buf;
        }
    }
    return combined;
}

bool OpenSslLockdownApi::generateRsa2048KeyPair(std::vector<uint8_t>& pkcs1_pub_der_out,
                                                 std::vector<uint8_t>& pkcs8_priv_der_out,
                                                 std::string& error_out) {
    pkcs1_pub_der_out.clear();
    wipeVec(pkcs8_priv_der_out);
    if (!ensureLoaded(&error_out)) {
        return false;
    }

    void* bn = sym_->BN_new();
    void* rsa = sym_->RSA_new();
    if (bn == NULL || rsa == NULL) {
        if (bn != NULL) sym_->BN_free(bn);
        if (rsa != NULL) sym_->RSA_free(rsa);
        error_out = "OpenSSL BN_new/RSA_new failed";
        return false;
    }
    clearOpenSslErrors();
    if (sym_->BN_set_word(bn, 65537UL) != 1 ||
        sym_->RSA_generate_key_ex(rsa, 2048, bn, NULL) != 1) {
        sym_->BN_free(bn);
        sym_->RSA_free(rsa);
        error_out = "RSA_generate_key_ex(2048) failed: " + lastOpenSslError();
        return false;
    }
    sym_->BN_free(bn);

    if (i2dHelper(sym_->i2d_RSAPublicKey, rsa, pkcs1_pub_der_out) <= 0) {
        sym_->RSA_free(rsa);
        error_out = "i2d_RSAPublicKey failed";
        return false;
    }

    std::vector<uint8_t> pkcs1_priv;
    if (i2dHelper(sym_->i2d_RSAPrivateKey, rsa, pkcs1_priv) <= 0) {
        sym_->RSA_free(rsa);
        pkcs1_pub_der_out.clear();
        error_out = "i2d_RSAPrivateKey failed";
        return false;
    }
    sym_->RSA_free(rsa);

    lockdown::wrapPkcs1PrivateKeyInPkcs8(pkcs1_priv, pkcs8_priv_der_out);
    wipeVec(pkcs1_priv);
    return true;
}

bool OpenSslLockdownApi::signSha256WithRsaPkcs8(const std::vector<uint8_t>& pkcs8_priv_der,
                                                 const std::vector<uint8_t>& data,
                                                 std::vector<uint8_t>& sig_out,
                                                 std::string& error_out) {
    sig_out.clear();
    if (!ensureLoaded(&error_out)) {
        return false;
    }
    if (pkcs8_priv_der.empty()) {
        error_out = "empty PKCS#8 private key";
        return false;
    }

    clearOpenSslErrors();
    const unsigned char* kp = &pkcs8_priv_der[0];
    void* pkey = sym_->d2i_AutoPrivateKey(NULL, &kp, static_cast<long>(pkcs8_priv_der.size()));
    if (pkey == NULL) {
        error_out = "d2i_AutoPrivateKey failed: " + lastOpenSslError();
        return false;
    }

    void* md_ctx = (sym_->EVP_MD_CTX_new != NULL) ? sym_->EVP_MD_CTX_new()
                                                  : sym_->EVP_MD_CTX_create();
    if (md_ctx == NULL) {
        sym_->EVP_PKEY_free(pkey);
        error_out = "EVP_MD_CTX allocation failed";
        return false;
    }

    bool ok = false;
    const void* sha256_md = sym_->EVP_sha256();
    if (sym_->EVP_DigestSignInit(md_ctx, NULL, sha256_md, NULL, pkey) == 1 &&
        (data.empty() || sym_->EVP_DigestUpdate(md_ctx, &data[0], data.size()) == 1)) {
        size_t sig_len = 0U;
        if (sym_->EVP_DigestSignFinal(md_ctx, NULL, &sig_len) == 1 && sig_len > 0U) {
            sig_out.resize(sig_len);
            if (sym_->EVP_DigestSignFinal(md_ctx, &sig_out[0], &sig_len) == 1) {
                sig_out.resize(sig_len);
                ok = true;
            }
        }
    }
    if (!ok) {
        sig_out.clear();
        error_out = "EVP_DigestSign failed: " + lastOpenSslError();
    }

    if (sym_->EVP_MD_CTX_free != NULL) {
        sym_->EVP_MD_CTX_free(md_ctx);
    } else {
        sym_->EVP_MD_CTX_destroy(md_ctx);
    }
    sym_->EVP_PKEY_free(pkey);
    return ok;
}

void* OpenSslLockdownApi::createClientSslCtx(std::string& error_out) {
    if (!ensureLoaded(&error_out)) {
        return NULL;
    }
    const void* method = (sym_->TLS_client_method != NULL)
                             ? sym_->TLS_client_method()
                             : sym_->TLSv1_2_client_method();
    if (method == NULL) {
        error_out = "TLS client method unavailable";
        return NULL;
    }
    clearOpenSslErrors();
    void* ctx = sym_->SSL_CTX_new(method);
    if (ctx == NULL) {
        error_out = "SSL_CTX_new failed: " + lastOpenSslError();
        return NULL;
    }
    sym_->SSL_CTX_ctrl(ctx,
                       kSslCtrlMode,
                       kSslModeEnablePartialWrite | kSslModeAcceptMovingWriteBuffer,
                       NULL);
    return ctx;
}

void OpenSslLockdownApi::freeSslCtx(void* ctx) {
    if (loaded_ && ctx != NULL && sym_->SSL_CTX_free != NULL) {
        sym_->SSL_CTX_free(ctx);
    }
}

bool OpenSslLockdownApi::createMemorySsl(void* ctx,
                                         const std::vector<uint8_t>& cert_der,
                                         const std::vector<uint8_t>& priv_der,
                                         void*& ssl_out,
                                         void*& rbio_out,
                                         void*& wbio_out,
                                         std::string& error_out) {
    ssl_out = NULL;
    rbio_out = NULL;
    wbio_out = NULL;
    if (!ensureLoaded(&error_out) || ctx == NULL) {
        return false;
    }
    if (cert_der.empty() || priv_der.empty()) {
        error_out = "empty Lockdown TLS certificate or private key";
        return false;
    }

    clearOpenSslErrors();
    void* ssl = sym_->SSL_new(ctx);
    if (ssl == NULL) {
        error_out = "SSL_new failed: " + lastOpenSslError();
        return false;
    }
    if (sym_->SSL_use_certificate_ASN1(ssl, &cert_der[0], static_cast<int>(cert_der.size())) != 1) {
        error_out = "SSL_use_certificate_ASN1 failed: " + lastOpenSslError();
        sym_->SSL_free(ssl);
        return false;
    }

    const unsigned char* kp = &priv_der[0];
    void* pkey = sym_->d2i_AutoPrivateKey(NULL, &kp, static_cast<long>(priv_der.size()));
    if (pkey == NULL) {
        error_out = "d2i_AutoPrivateKey failed: " + lastOpenSslError();
        sym_->SSL_free(ssl);
        return false;
    }
    const int key_ok = sym_->SSL_use_PrivateKey(ssl, pkey);
    sym_->EVP_PKEY_free(pkey);
    if (key_ok != 1) {
        error_out = "SSL_use_PrivateKey failed: " + lastOpenSslError();
        sym_->SSL_free(ssl);
        return false;
    }

    void* rbio = sym_->BIO_new(sym_->BIO_s_mem());
    void* wbio = sym_->BIO_new(sym_->BIO_s_mem());
    if (rbio == NULL || wbio == NULL) {
        if (rbio != NULL) sym_->BIO_free(rbio);
        if (wbio != NULL) sym_->BIO_free(wbio);
        sym_->SSL_free(ssl);
        error_out = "BIO_new(BIO_s_mem) failed";
        return false;
    }

    sym_->SSL_set_bio(ssl, rbio, wbio);
    sym_->SSL_set_connect_state(ssl);
    ssl_out = ssl;
    rbio_out = rbio;
    wbio_out = wbio;
    return true;
}

void OpenSslLockdownApi::freeSsl(void* ssl) {
    if (loaded_ && ssl != NULL && sym_->SSL_free != NULL) {
        sym_->SSL_free(ssl);
    }
}

void OpenSslLockdownApi::bioWrite(void* bio, const uint8_t* data, size_t len) {
    if (!loaded_ || bio == NULL || data == NULL || len == 0U) {
        return;
    }
    size_t offset = 0U;
    while (offset < len) {
        const int chunk = static_cast<int>(
            (len - offset > 65536U) ? 65536U : (len - offset));
        const int written = sym_->BIO_write(bio, data + offset, chunk);
        if (written <= 0) {
            break;
        }
        offset += static_cast<size_t>(written);
    }
}

void OpenSslLockdownApi::bioDrain(void* bio, std::vector<uint8_t>& out) {
    if (!loaded_ || bio == NULL) {
        return;
    }
    for (;;) {
        const size_t pending = sym_->BIO_ctrl_pending(bio);
        if (pending == 0U) {
            break;
        }
        const size_t old_sz = out.size();
        const size_t to_read = pending > 16384U ? 16384U : pending;
        out.resize(old_sz + to_read);
        const int n = sym_->BIO_read(bio, &out[old_sz], static_cast<int>(to_read));
        if (n <= 0) {
            out.resize(old_sz);
            break;
        }
        out.resize(old_sz + static_cast<size_t>(n));
    }
}

int OpenSslLockdownApi::sslDoHandshake(void* ssl) {
    if (!loaded_ || ssl == NULL) {
        return -1;
    }
    clearOpenSslErrors();
    return sym_->SSL_do_handshake(ssl);
}

int OpenSslLockdownApi::sslRead(void* ssl, uint8_t* buf, int cap) {
    if (!loaded_ || ssl == NULL) {
        return -1;
    }
    clearOpenSslErrors();
    return sym_->SSL_read(ssl, buf, cap);
}

int OpenSslLockdownApi::sslWrite(void* ssl, const uint8_t* buf, int len) {
    if (!loaded_ || ssl == NULL) {
        return -1;
    }
    clearOpenSslErrors();
    return sym_->SSL_write(ssl, buf, len);
}

int OpenSslLockdownApi::sslGetError(void* ssl, int ret) {
    return (loaded_ && ssl != NULL) ? sym_->SSL_get_error(ssl, ret) : -1;
}

void OpenSslLockdownApi::sslShutdown(void* ssl) {
    if (loaded_ && ssl != NULL && sym_->SSL_shutdown != NULL) {
        clearOpenSslErrors();
        sym_->SSL_shutdown(ssl);
    }
}

// ------------------------------------------------------------------------------------------------
// OpenSslLockdownCryptoProvider
// ------------------------------------------------------------------------------------------------

OpenSslLockdownCryptoProvider::OpenSslLockdownCryptoProvider()
    : host_cached_(false), prewarm_epoch_sec_(0) {}

OpenSslLockdownCryptoProvider::~OpenSslLockdownCryptoProvider() {
    waitForPrewarm();
    LockGuard lock(cache_mu_);
    host_cached_ = false;
    wipeVec(cached_root_priv_der_);
    wipeVec(cached_root_priv_pem_);
    cached_root_cert_pem_.clear();
    wipeVec(cached_host_priv_pem_);
    cached_host_cert_pem_.clear();
}

bool OpenSslLockdownCryptoProvider::isAvailable(std::string* reason_out) const {
    return OpenSslLockdownApi::instance().ensureLoaded(reason_out);
}

bool OpenSslLockdownCryptoProvider::hasCachedHostMaterial() const {
    LockGuard lock(cache_mu_);
    return host_cached_;
}

bool OpenSslLockdownCryptoProvider::seedHostMaterial(
    const std::vector<uint8_t>& root_private_key_pem,
    const std::vector<uint8_t>& root_certificate_pem,
    const std::vector<uint8_t>& host_private_key_pem,
    const std::vector<uint8_t>& host_certificate_pem) {
    if (root_private_key_pem.empty() || root_certificate_pem.empty() ||
        host_private_key_pem.empty() || host_certificate_pem.empty()) {
        return false;
    }
    std::vector<uint8_t> root_priv_der;
    std::vector<uint8_t> dummy;
    if (!lockdown::pemDecode(&root_private_key_pem[0], root_private_key_pem.size(),
                             "PRIVATE KEY", root_priv_der, NULL) ||
        !lockdown::pemDecode(&root_certificate_pem[0], root_certificate_pem.size(),
                             "CERTIFICATE", dummy, NULL) ||
        !lockdown::pemDecode(&host_private_key_pem[0], host_private_key_pem.size(),
                             "PRIVATE KEY", dummy, NULL) ||
        !lockdown::pemDecode(&host_certificate_pem[0], host_certificate_pem.size(),
                             "CERTIFICATE", dummy, NULL)) {
        wipeVec(root_priv_der);
        wipeVec(dummy);
        return false;
    }
    wipeVec(dummy);

    LockGuard lock(cache_mu_);
    wipeVec(cached_root_priv_der_);
    wipeVec(cached_root_priv_pem_);
    wipeVec(cached_host_priv_pem_);
    cached_root_priv_der_.swap(root_priv_der);
    cached_root_priv_pem_ = root_private_key_pem;
    cached_root_cert_pem_ = root_certificate_pem;
    cached_host_priv_pem_ = host_private_key_pem;
    cached_host_cert_pem_ = host_certificate_pem;
    host_cached_ = true;
    return true;
}

void OpenSslLockdownCryptoProvider::prewarmThreadEntry(void* arg) {
    OpenSslLockdownCryptoProvider* self =
        static_cast<OpenSslLockdownCryptoProvider*>(arg);
    if (self != NULL) {
        self->runPrewarm();
    }
}

bool OpenSslLockdownCryptoProvider::generateHostMaterial(
    int64_t now_epoch_sec,
    std::vector<uint8_t>& root_priv_der_out,
    std::vector<uint8_t>& root_priv_pem_out,
    std::vector<uint8_t>& root_cert_pem_out,
    std::vector<uint8_t>& host_priv_pem_out,
    std::vector<uint8_t>& host_cert_pem_out,
    std::string& error_out) {
    wipeVec(root_priv_der_out);
    wipeVec(root_priv_pem_out);
    root_cert_pem_out.clear();
    wipeVec(host_priv_pem_out);
    host_cert_pem_out.clear();

    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    std::vector<uint8_t> root_pub_der;
    std::vector<uint8_t> root_priv_der;
    if (!api.generateRsa2048KeyPair(root_pub_der, root_priv_der, error_out)) {
        return false;
    }

    std::vector<uint8_t> host_pub_der;
    std::vector<uint8_t> host_priv_der;
    if (!api.generateRsa2048KeyPair(host_pub_der, host_priv_der, error_out)) {
        wipeVec(root_priv_der);
        return false;
    }

    std::vector<uint8_t> root_tbs, host_tbs;
    std::vector<uint8_t> root_sig, host_sig;
    const bool built =
        lockdown::buildLockdownTbsCertificate(root_pub_der, now_epoch_sec, true, false,
                                              root_tbs, &error_out) &&
        lockdown::buildLockdownTbsCertificate(host_pub_der, now_epoch_sec, false, false,
                                              host_tbs, &error_out) &&
        api.signSha256WithRsaPkcs8(root_priv_der, root_tbs, root_sig, error_out) &&
        api.signSha256WithRsaPkcs8(root_priv_der, host_tbs, host_sig, error_out);

    if (!built) {
        wipeVec(root_priv_der);
        wipeVec(host_priv_der);
        return false;
    }

    std::vector<uint8_t> root_cert_der, host_cert_der;
    lockdown::wrapSignedCertificateDer(root_tbs, root_sig, root_cert_der);
    lockdown::wrapSignedCertificateDer(host_tbs, host_sig, host_cert_der);

    root_cert_pem_out =
        lockdown::pemEncode("CERTIFICATE", &root_cert_der[0], root_cert_der.size());
    host_cert_pem_out =
        lockdown::pemEncode("CERTIFICATE", &host_cert_der[0], host_cert_der.size());
    root_priv_pem_out =
        lockdown::pemEncode("PRIVATE KEY", &root_priv_der[0], root_priv_der.size());
    host_priv_pem_out =
        lockdown::pemEncode("PRIVATE KEY", &host_priv_der[0], host_priv_der.size());
    root_priv_der_out.swap(root_priv_der);

    wipeVec(host_priv_der);
    return true;
}

void OpenSslLockdownCryptoProvider::runPrewarm() {
    std::vector<uint8_t> root_priv_der;
    std::vector<uint8_t> root_priv_pem;
    std::vector<uint8_t> root_cert_pem;
    std::vector<uint8_t> host_priv_pem;
    std::vector<uint8_t> host_cert_pem;
    std::string err;
    if (!generateHostMaterial(prewarm_epoch_sec_, root_priv_der, root_priv_pem, root_cert_pem,
                              host_priv_pem, host_cert_pem, err)) {
        CARPLAY_LOG_WARN(kTag, "Lockdown host key prewarm failed: %s", err.c_str());
        return;
    }
    bool stored = false;
    {
        LockGuard lock(cache_mu_);
        if (!host_cached_) {
            cached_root_priv_der_.swap(root_priv_der);
            cached_root_priv_pem_.swap(root_priv_pem);
            cached_root_cert_pem_.swap(root_cert_pem);
            cached_host_priv_pem_.swap(host_priv_pem);
            cached_host_cert_pem_.swap(host_cert_pem);
            host_cached_ = true;
            stored = true;
        }
    }
    wipeVec(root_priv_der);
    wipeVec(root_priv_pem);
    wipeVec(host_priv_pem);
    if (stored) {
        CARPLAY_LOG_INFO(kTag, "Lockdown RSA-2048 host pairing keys prewarmed in background");
    }
}

void OpenSslLockdownCryptoProvider::prewarmHostMaterialAsync(int64_t now_epoch_sec) {
    if (hasCachedHostMaterial() || prewarm_thread_.running()) {
        return;
    }
    // Load libcrypto/libssl on the calling thread before spawning the worker so dlopen and
    // symbol tables are immutable when the worker runs.
    if (!OpenSslLockdownApi::instance().ensureLoaded()) {
        return;
    }
    prewarm_epoch_sec_ = now_epoch_sec;
    if (!prewarm_thread_.start(&OpenSslLockdownCryptoProvider::prewarmThreadEntry, this)) {
        CARPLAY_LOG_WARN(kTag, "failed to start Lockdown host key prewarm thread");
    }
}

void OpenSslLockdownCryptoProvider::waitForPrewarm() {
    prewarm_thread_.join();
}

bool OpenSslLockdownCryptoProvider::generatePairRecord(
    const std::vector<uint8_t>& device_public_key_pkcs1_pem,
    const std::string& wifi_mac,
    const std::string& host_id,
    const std::string& system_buid,
    const std::string& device_id,
    int64_t now_epoch_sec,
    lockdown::LockdownPairRecord& out,
    std::string& error_out) {
    out.wipe();
    out.device_id = device_id;
    out.host_id = host_id;
    out.system_buid = system_buid;
    out.wifi_mac = wifi_mac.empty() ? std::string("00:00:00:00:00:00") : wifi_mac;

    std::vector<uint8_t> dev_pub_der;
    if (!lockdown::extractDevicePkcs1PublicKeyDer(
            device_public_key_pkcs1_pem, dev_pub_der, &error_out)) {
        return false;
    }

    std::vector<uint8_t> root_priv_der;
    std::vector<uint8_t> root_priv_pem;
    std::vector<uint8_t> root_cert_pem;
    std::vector<uint8_t> host_priv_pem;
    std::vector<uint8_t> host_cert_pem;
    bool got_cached = false;
    {
        LockGuard lock(cache_mu_);
        if (host_cached_) {
            root_priv_der = cached_root_priv_der_;
            root_priv_pem = cached_root_priv_pem_;
            root_cert_pem = cached_root_cert_pem_;
            host_priv_pem = cached_host_priv_pem_;
            host_cert_pem = cached_host_cert_pem_;
            got_cached = true;
        }
    }

    if (!got_cached) {
        // Join any in-flight background prewarm first so we reuse its work and avoid
        // concurrent OpenSSL 1.0.x access.
        waitForPrewarm();
        LockGuard lock(cache_mu_);
        if (host_cached_) {
            root_priv_der = cached_root_priv_der_;
            root_priv_pem = cached_root_priv_pem_;
            root_cert_pem = cached_root_cert_pem_;
            host_priv_pem = cached_host_priv_pem_;
            host_cert_pem = cached_host_cert_pem_;
            got_cached = true;
        }
    }

    if (!got_cached) {
        if (!generateHostMaterial(now_epoch_sec, root_priv_der, root_priv_pem, root_cert_pem,
                                  host_priv_pem, host_cert_pem, error_out)) {
            return false;
        }
        LockGuard lock(cache_mu_);
        if (!host_cached_) {
            cached_root_priv_der_ = root_priv_der;
            cached_root_priv_pem_ = root_priv_pem;
            cached_root_cert_pem_ = root_cert_pem;
            cached_host_priv_pem_ = host_priv_pem;
            cached_host_cert_pem_ = host_cert_pem;
            host_cached_ = true;
        }
    }

    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    std::vector<uint8_t> dev_tbs;
    std::vector<uint8_t> dev_sig;
    const bool built =
        lockdown::buildLockdownTbsCertificate(dev_pub_der, now_epoch_sec, false, true,
                                              dev_tbs, &error_out) &&
        api.signSha256WithRsaPkcs8(root_priv_der, dev_tbs, dev_sig, error_out);
    wipeVec(root_priv_der);

    if (!built) {
        wipeVec(root_priv_pem);
        wipeVec(host_priv_pem);
        return false;
    }

    std::vector<uint8_t> dev_cert_der;
    lockdown::wrapSignedCertificateDer(dev_tbs, dev_sig, dev_cert_der);

    out.device_public_key_pem = device_public_key_pkcs1_pem;
    out.root_certificate_pem.swap(root_cert_pem);
    out.host_certificate_pem.swap(host_cert_pem);
    out.device_certificate_pem =
        lockdown::pemEncode("CERTIFICATE", &dev_cert_der[0], dev_cert_der.size());
    out.root_private_key_pem.swap(root_priv_pem);
    out.host_private_key_pem.swap(host_priv_pem);
    return true;
}

// ------------------------------------------------------------------------------------------------
// OpenSslLockdownTlsSession
// ------------------------------------------------------------------------------------------------

OpenSslLockdownTlsSession::OpenSslLockdownTlsSession()
    : ctx_(NULL), ssl_(NULL), rbio_(NULL), wbio_(NULL), established_(false) {}

OpenSslLockdownTlsSession::~OpenSslLockdownTlsSession() {
    cleanup();
}

void OpenSslLockdownTlsSession::cleanup() {
    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    if (ssl_ != NULL) {
        api.freeSsl(ssl_);
        ssl_ = NULL;
    }
    if (ctx_ != NULL) {
        api.freeSslCtx(ctx_);
        ctx_ = NULL;
    }
    rbio_ = NULL;
    wbio_ = NULL;
    established_ = false;
    tx_encrypted_.clear();
    wipeVec(pending_tx_plain_);
}

bool OpenSslLockdownTlsSession::startHandshake(const lockdown::LockdownPairRecord& record,
                                               std::string& error_out) {
    cleanup();
    std::vector<uint8_t> cert_der;
    if (!lockdown::pemDecode(
            record.root_certificate_pem.empty() ? NULL : &record.root_certificate_pem[0],
            record.root_certificate_pem.size(),
            "CERTIFICATE",
            cert_der,
            &error_out)) {
        return false;
    }

    std::vector<uint8_t> priv_der;
    if (!lockdown::pemDecode(
            record.root_private_key_pem.empty() ? NULL : &record.root_private_key_pem[0],
            record.root_private_key_pem.size(),
            "PRIVATE KEY",
            priv_der,
            &error_out)) {
        if (!lockdown::pemDecode(
                record.root_private_key_pem.empty() ? NULL : &record.root_private_key_pem[0],
                record.root_private_key_pem.size(),
                "RSA PRIVATE KEY",
                priv_der,
                &error_out)) {
            return false;
        }
    }

    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    ctx_ = api.createClientSslCtx(error_out);
    if (ctx_ == NULL) {
        wipeVec(priv_der);
        return false;
    }
    const bool ok = api.createMemorySsl(ctx_, cert_der, priv_der, ssl_, rbio_, wbio_, error_out);
    wipeVec(priv_der);
    if (!ok) {
        cleanup();
        return false;
    }
    return true;
}

void OpenSslLockdownTlsSession::feedEncrypted(const uint8_t* data, size_t len) {
    if (rbio_ != NULL && data != NULL && len > 0U) {
        OpenSslLockdownApi::instance().bioWrite(rbio_, data, len);
    }
}

void OpenSslLockdownTlsSession::takeEncrypted(std::vector<uint8_t>& out) {
    out.clear();
    if (wbio_ != NULL) {
        OpenSslLockdownApi::instance().bioDrain(wbio_, tx_encrypted_);
    }
    out.swap(tx_encrypted_);
}

lockdown::TlsStepStatus OpenSslLockdownTlsSession::stepHandshake(std::string& error_out) {
    if (ssl_ == NULL) {
        error_out = "TLS session not initialized";
        return lockdown::kTlsError;
    }
    if (established_) {
        return lockdown::kTlsEstablished;
    }
    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    const int rc = api.sslDoHandshake(ssl_);
    api.bioDrain(wbio_, tx_encrypted_);
    if (rc == 1) {
        established_ = true;
        return lockdown::kTlsEstablished;
    }
    const int err = api.sslGetError(ssl_, rc);
    if (err == kSslErrorWantRead || err == kSslErrorWantWrite) {
        return lockdown::kTlsWantIo;
    }
    error_out = "TLS handshake failed: " + api.lastOpenSslError();
    return lockdown::kTlsError;
}

bool OpenSslLockdownTlsSession::flushPendingPlaintext(std::string& error_out) {
    if (ssl_ == NULL || !established_) {
        error_out = "TLS session not established";
        return false;
    }
    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    int want_write_retries = 0;
    while (!pending_tx_plain_.empty()) {
        const int chunk = static_cast<int>(
            (pending_tx_plain_.size() > 16384U) ? 16384U : pending_tx_plain_.size());
        const size_t before_tx = tx_encrypted_.size();
        const int rc = api.sslWrite(ssl_, &pending_tx_plain_[0], chunk);
        api.bioDrain(wbio_, tx_encrypted_);
        if (rc > 0) {
            const size_t written = static_cast<size_t>(rc);
            if (written >= pending_tx_plain_.size()) {
                wipeVec(pending_tx_plain_);
            } else {
                pending_tx_plain_.erase(pending_tx_plain_.begin(),
                                        pending_tx_plain_.begin() + static_cast<ptrdiff_t>(written));
            }
            want_write_retries = 0;
            continue;
        }
        const int err = api.sslGetError(ssl_, rc);
        if (err == kSslErrorWantRead) {
            // Peer renegotiation / handshake data needed before SSL_write can proceed;
            // keep remaining plaintext queued so Reactor never spins.
            return true;
        }
        if (err == kSslErrorWantWrite &&
            tx_encrypted_.size() > before_tx &&
            want_write_retries < 4) {
            ++want_write_retries;
            continue;
        }
        error_out = "SSL_write failed: " + api.lastOpenSslError();
        return false;
    }
    return true;
}

bool OpenSslLockdownTlsSession::sendPlaintext(const uint8_t* data,
                                              size_t len,
                                              std::string& error_out) {
    if (ssl_ == NULL || !established_) {
        error_out = "TLS session not established";
        return false;
    }
    if (len == 0U) {
        return true;
    }
    if (data == NULL) {
        error_out = "null plaintext buffer";
        return false;
    }
    if (pending_tx_plain_.size() > kMaxPendingPlaintextBytes ||
        len > kMaxPendingPlaintextBytes - pending_tx_plain_.size()) {
        error_out = "TLS pending plaintext buffer overflow";
        return false;
    }
    pending_tx_plain_.insert(pending_tx_plain_.end(), data, data + len);
    return flushPendingPlaintext(error_out);
}

lockdown::TlsStepStatus OpenSslLockdownTlsSession::readPlaintext(std::vector<uint8_t>& out,
                                                                 bool& eof_out,
                                                                 std::string& error_out) {
    out.clear();
    eof_out = false;
    if (ssl_ == NULL || !established_) {
        error_out = "TLS session not established";
        return lockdown::kTlsError;
    }
    OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
    uint8_t buf[16384];
    for (;;) {
        const int rc = api.sslRead(ssl_, buf, static_cast<int>(sizeof(buf)));
        api.bioDrain(wbio_, tx_encrypted_);
        if (rc > 0) {
            out.insert(out.end(), buf, buf + rc);
            continue;
        }
        const int err = api.sslGetError(ssl_, rc);
        if (err == kSslErrorWantRead || err == kSslErrorWantWrite) {
            if (!pending_tx_plain_.empty() && !flushPendingPlaintext(error_out)) {
                return lockdown::kTlsError;
            }
            return lockdown::kTlsWantIo;
        }
        if (err == kSslErrorZeroReturn || (rc == 0 && err == kSslErrorNone)) {
            eof_out = true;
            return lockdown::kTlsWantIo;
        }
        error_out = "SSL_read failed: " + api.lastOpenSslError();
        return lockdown::kTlsError;
    }
}

void OpenSslLockdownTlsSession::shutdown() {
    if (ssl_ != NULL) {
        OpenSslLockdownApi& api = OpenSslLockdownApi::instance();
        api.sslShutdown(ssl_);
        api.bioDrain(wbio_, tx_encrypted_);
    }
}

}  // namespace platform
}  // namespace carplay
