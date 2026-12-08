#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#define MIN_VALID_EPOCH 1704067200L /* 2024-01-01 00:00:00 UTC */

static int test_rtc_and_ca_bundle(void) {
    time_t now = time(NULL);
    if (now < MIN_VALID_EPOCH) {
        fprintf(stderr, "FAIL: RTC clock invalid (%ld < %ld); TLS must fail closed\n",
                (long)now, (long)MIN_VALID_EPOCH);
        return 1;
    }

    const char* ca_path = "/etc/ssl/certs/ca-bundle.crt";
    FILE* f = fopen(ca_path, "r");
    if (!f) {
        fprintf(stderr, "FAIL: cannot open %s\n", ca_path);
        return 1;
    }
    int cert_count = 0;
    X509_STORE* store = X509_STORE_new();
    if (!store) { fclose(f); return 1; }

    X509* cert = NULL;
    while ((cert = PEM_read_X509(f, NULL, NULL, NULL)) != NULL) {
        if (X509_STORE_add_cert(store, cert) == 1) {
            cert_count++;
        }
        X509_free(cert);
    }
    fclose(f);
    ERR_clear_error();

    if (cert_count < 50) {
        fprintf(stderr, "FAIL: CA bundle loaded only %d certs (expected >= 50)\n", cert_count);
        X509_STORE_free(store);
        return 1;
    }

    /* Verify SSL_CTX loads CA bundle cleanly */
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) { X509_STORE_free(store); return 1; }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    if (SSL_CTX_load_verify_locations(ctx, ca_path, NULL) != 1) {
        fprintf(stderr, "FAIL: SSL_CTX_load_verify_locations failed\n");
        SSL_CTX_free(ctx);
        X509_STORE_free(store);
        return 1;
    }

    /* Fail-closed verification: verify a cert whose validity window is in the past fails */
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
    X509* test_cert = X509_new();
    X509_set_version(test_cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(test_cert), 1);
    X509_gmtime_adj(X509_get_notBefore(test_cert), -86400 * 30);
    X509_gmtime_adj(X509_get_notAfter(test_cert), -86400 * 1); /* Expired yesterday */
    X509_set_pubkey(test_cert, pkey);
    X509_NAME* name = X509_get_subject_name(test_cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"expired.myos.test", -1, -1, 0);
    X509_set_issuer_name(test_cert, name);
    X509_sign(test_cert, pkey, NULL);

    X509_STORE* tmp_store = X509_STORE_new();
    X509_STORE_add_cert(tmp_store, test_cert);
    X509_STORE_CTX* sctx = X509_STORE_CTX_new();
    X509_STORE_CTX_init(sctx, tmp_store, test_cert, NULL);
    int vrc = X509_verify_cert(sctx);
    int verr = X509_STORE_CTX_get_error(sctx);
    X509_STORE_CTX_free(sctx);
    X509_STORE_free(tmp_store);
    X509_free(test_cert);
    EVP_PKEY_free(pkey);
    SSL_CTX_free(ctx);
    X509_STORE_free(store);

    if (vrc == 1 || verr != X509_V_ERR_CERT_HAS_EXPIRED) {
        fprintf(stderr, "FAIL: expired cert was not rejected (vrc=%d err=%d)\n", vrc, verr);
        return 1;
    }

    printf("SSL_CA_AND_RTC_OK version=\"%s\" rtc=%ld ca_certs=%d expired_rejected=yes\n",
           OpenSSL_version(OPENSSL_VERSION), (long)now, cert_count);
    return 0;
}

static int test_ed25519(void) {
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
    if (!pkey) { fprintf(stderr, "FAIL: ED25519 keygen\n"); return 1; }

    unsigned char msg[] = "MyOS mpkg Ed25519 verification payload";
    unsigned char sig[64];
    size_t siglen = sizeof(sig);

    EVP_MD_CTX* mctx = EVP_MD_CTX_new();
    if (EVP_DigestSignInit(mctx, NULL, NULL, NULL, pkey) != 1 ||
        EVP_DigestSign(mctx, sig, &siglen, msg, sizeof(msg) - 1) != 1) {
        fprintf(stderr, "FAIL: ED25519 sign\n");
        EVP_MD_CTX_free(mctx);
        EVP_PKEY_free(pkey);
        return 1;
    }
    EVP_MD_CTX_free(mctx);

    /* Valid signature must pass */
    mctx = EVP_MD_CTX_new();
    int ok1 = (EVP_DigestVerifyInit(mctx, NULL, NULL, NULL, pkey) == 1 &&
               EVP_DigestVerify(mctx, sig, siglen, msg, sizeof(msg) - 1) == 1);
    EVP_MD_CTX_free(mctx);

    /* Tampered message must fail */
    msg[0] ^= 0x01;
    mctx = EVP_MD_CTX_new();
    int ok2 = (EVP_DigestVerifyInit(mctx, NULL, NULL, NULL, pkey) == 1 &&
               EVP_DigestVerify(mctx, sig, siglen, msg, sizeof(msg) - 1) == 1);
    EVP_MD_CTX_free(mctx);
    EVP_PKEY_free(pkey);

    if (!ok1 || ok2) {
        fprintf(stderr, "FAIL: ED25519 verify ok1=%d ok2=%d\n", ok1, ok2);
        return 1;
    }
    printf("SSL_ED25519_OK siglen=%lu tamper_rejected=yes\n", (unsigned long)siglen);
    return 0;
}

int main(void) {
    if (test_rtc_and_ca_bundle() != 0) return 1;
    if (test_ed25519() != 0) return 1;
    printf("SSL_ALL_TESTS_PASSED\n");
    return 0;
}
