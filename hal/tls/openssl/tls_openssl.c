/*
 * tls_openssl.c
 *
 * TLS API for TCP/IP protocol stacks
 *
 * Implementation of the TLS abstraction layer for OpenSSL
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hal_thread.h"
#include "hal_time.h"
#include "lib_memory.h"
#include "linked_list.h"
#include "tls_socket.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>

#ifndef CONFIG_DEBUG_TLS
#define CONFIG_DEBUG_TLS 0
#endif

#if (CONFIG_DEBUG_TLS == 1)
#include <stdio.h>
#define DEBUG_PRINT(appId, fmt, ...) fprintf(stderr, "%s: " fmt, appId, ##__VA_ARGS__)
#else
#define DEBUG_PRINT(fmt, ...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
    } while (0)
#endif

typedef enum
{
    TLS_HANDSHAKE_FAILED = -1,
    TLS_HANDSHAKE_PENDING = 0,
    TLS_HANDSHAKE_COMPLETE = 1
} TLSHandshakeState;

struct sTLSConfiguration
{
    SSL_CTX* ctx;

    X509* ownCertificate;
    char* ownCertificateFile;
    EVP_PKEY* ownKey;

    LinkedList /* <X509*> */ caCertificates;
    LinkedList /* <X509*> */ allowedCertificates;
    LinkedList /* <uint8_t[32]> */ allowedCertificateFingerprints;
    LinkedList /* <X509_NAME*> */ allowedCertificateDNs;
    LinkedList /* <X509_CRL*> */ crls;
    Semaphore configMutex;
    int ownerCount;

    bool chainValidation;
    bool allowOnlyKnownCertificates;
    bool timeValidation;
    bool clientMode;

    uint32_t handshakeTimeoutInMs;
    int renegotiationTimeInMs;
    int renegotiationTimeoutInMs;
    int minKeyLengthInBits;

    TLSConfigVersion minVersion;
    TLSConfigVersion maxVersion;

    TLSConfiguration_EventHandler eventHandler;
    void* eventHandlerParameter;

    bool setupComplete;

    bool useSessionResumption;
    int sessionResumptionInterval;
    SSL_SESSION* savedSession;
    char savedSessionPeer[61];

    int maxCertificateSizeInBytes;
    char* cipherList;

    uint64_t crlUpdated;

    LinkedList peerVersionCache;
};

struct sPeerVersionCacheEntry
{
    unsigned char certificateDigest[EVP_MAX_MD_SIZE];
    unsigned int certificateDigestLength;
    TLSConfigVersion version;
};

struct sTLSSocket
{
    SSL* ssl;
    Socket socket;
    TLSConfiguration tlsConfig;
    TLSHandshakeState initialHandshakeState;
    uint64_t initialHandshakeDeadline;
    bool storePeerCert;
    X509* peerCertificate;
    uint8_t* peerCert;
    int peerCertLength;

    uint64_t lastRenegotiationTime;
    uint64_t renegotiationStartTime;
    uint64_t crlUpdated;
    int completedHandshakes;
    int renegotiationHandshakeCount;
    int verifyError;
    bool peerValidationFailed;
    bool renegotiationInProgress;
    bool renegotiationFailed;
    bool crlRevalidationPending;
};

static BIO_METHOD* socketBioMethod = NULL;

static void
raiseSecurityEvent(TLSConfiguration config, TLSEventLevel eventCategory, int eventCode, const char* message,
                   TLSSocket socket)
{
    if (config->eventHandler)
        config->eventHandler(config->eventHandlerParameter, eventCategory, eventCode, message, (TLSConnection)socket);
}

static void
raiseVerifyEvent(TLSConfiguration config, int error, TLSSocket socket);

static void
tlsInfoCallback(const SSL* ssl, int where, int ret)
{
    (void)ret;

    if (where & SSL_CB_HANDSHAKE_DONE)
    {
        TLSSocket socket = (TLSSocket)SSL_get_app_data(ssl);

        if (socket)
            socket->completedHandshakes++;
    }
}

static void
freePeerVersionCacheEntry(void* entry)
{
    if (entry)
        GLOBAL_FREEMEM(entry);
}

static void
markPeerValidationFailed(TLSSocket socket, int error)
{
    socket->peerValidationFailed = true;

    if (socket->verifyError == X509_V_OK)
        socket->verifyError = error;
}

static void
resetSetupComplete(TLSConfiguration self)
{
    SSL_SESSION_free(self->savedSession);
    self->savedSession = NULL;
    if (self->setupComplete)
    {
        SSL_CTX_free(self->ctx);
        self->ctx = NULL;
        self->setupComplete = false;
    }
}

static bool
compareCertificates(X509* cert1, X509* cert2)
{
    if ((cert1 == NULL) || (cert2 == NULL))
        return false;

    int cert1Len = i2d_X509(cert1, NULL);
    int cert2Len = i2d_X509(cert2, NULL);

    if ((cert1Len <= 0) || (cert1Len != cert2Len))
        return false;

    unsigned char* cert1Der = (unsigned char*)GLOBAL_MALLOC(cert1Len);
    unsigned char* cert2Der = (unsigned char*)GLOBAL_MALLOC(cert2Len);

    if ((cert1Der == NULL) || (cert2Der == NULL))
    {
        if (cert1Der)
            GLOBAL_FREEMEM(cert1Der);
        if (cert2Der)
            GLOBAL_FREEMEM(cert2Der);
        return false;
    }

    unsigned char* cert1Ptr = cert1Der;
    unsigned char* cert2Ptr = cert2Der;

    i2d_X509(cert1, &cert1Ptr);
    i2d_X509(cert2, &cert2Ptr);

    bool result = (memcmp(cert1Der, cert2Der, cert1Len) == 0);

    GLOBAL_FREEMEM(cert1Der);
    GLOBAL_FREEMEM(cert2Der);

    return result;
}

static X509*
loadCertificateFromBuffer(uint8_t* certificate, int certLen)
{
    X509* cert = NULL;
    BIO* bio = BIO_new_mem_buf(certificate, certLen);

    if (bio)
    {
        cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
        BIO_free(bio);
    }

    if (cert == NULL)
    {
        const unsigned char* certPtr = certificate;
        cert = d2i_X509(NULL, &certPtr, certLen);
    }

    return cert;
}

static X509*
loadCertificateFromFile(const char* filename)
{
    X509* cert = NULL;
    BIO* bio = BIO_new_file(filename, "rb");

    if (bio)
    {
        cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);

        if (cert == NULL)
        {
            BIO_free(bio);
            bio = BIO_new_file(filename, "rb");

            if (bio)
                cert = d2i_X509_bio(bio, NULL);
        }

        if (bio)
            BIO_free(bio);
    }

    return cert;
}

static bool
loadCertificatesFromFile(LinkedList certificates, const char* filename)
{
    bool imported = false;
    BIO* bio = BIO_new_file(filename, "rb");

    if (bio == NULL)
        return false;

    while (true)
    {
        X509* cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);

        if (cert == NULL)
            break;

        LinkedList_add(certificates, cert);
        imported = true;
    }

    BIO_free(bio);

    if (imported)
    {
        ERR_clear_error();
        return true;
    }

    X509* cert = loadCertificateFromFile(filename);

    if (cert)
    {
        LinkedList_add(certificates, cert);
        return true;
    }

    return false;
}

static EVP_PKEY*
loadPrivateKeyFromBuffer(uint8_t* key, int keyLen, const char* keyPassword)
{
    EVP_PKEY* privateKey = NULL;
    BIO* bio = BIO_new_mem_buf(key, keyLen);

    if (bio)
    {
        privateKey = PEM_read_bio_PrivateKey(bio, NULL, NULL, (void*)keyPassword);
        BIO_free(bio);
    }

    if (privateKey == NULL)
    {
        const unsigned char* keyPtr = key;
        privateKey = d2i_AutoPrivateKey(NULL, &keyPtr, keyLen);
    }

    return privateKey;
}

static EVP_PKEY*
loadPrivateKeyFromFile(const char* filename, const char* keyPassword)
{
    EVP_PKEY* privateKey = NULL;
    BIO* bio = BIO_new_file(filename, "rb");

    if (bio)
    {
        privateKey = PEM_read_bio_PrivateKey(bio, NULL, NULL, (void*)keyPassword);

        if (privateKey == NULL)
        {
            BIO_free(bio);
            bio = BIO_new_file(filename, "rb");

            if (bio)
                privateKey = d2i_PrivateKey_bio(bio, NULL);
        }

        if (bio)
            BIO_free(bio);
    }

    return privateKey;
}

static X509_CRL*
loadCRLFromBuffer(uint8_t* crl, int crlLen)
{
    X509_CRL* crlObj = NULL;
    BIO* bio = BIO_new_mem_buf(crl, crlLen);

    if (bio)
    {
        crlObj = PEM_read_bio_X509_CRL(bio, NULL, NULL, NULL);
        BIO_free(bio);
    }

    if (crlObj == NULL)
    {
        const unsigned char* crlPtr = crl;
        crlObj = d2i_X509_CRL(NULL, &crlPtr, crlLen);
    }

    return crlObj;
}

static X509_CRL*
loadCRLFromFile(const char* filename)
{
    X509_CRL* crlObj = NULL;
    BIO* bio = BIO_new_file(filename, "rb");

    if (bio)
    {
        crlObj = PEM_read_bio_X509_CRL(bio, NULL, NULL, NULL);

        if (crlObj == NULL)
        {
            BIO_free(bio);
            bio = BIO_new_file(filename, "rb");

            if (bio)
                crlObj = d2i_X509_CRL_bio(bio, NULL);
        }

        if (bio)
            BIO_free(bio);
    }

    return crlObj;
}

static int
getOpenSSLVersion(TLSConfigVersion version)
{
    switch (version)
    {
    case TLS_VERSION_TLS_1_0:
        return TLS1_VERSION;
    case TLS_VERSION_TLS_1_1:
        return TLS1_1_VERSION;
    case TLS_VERSION_TLS_1_2:
        return TLS1_2_VERSION;
    case TLS_VERSION_TLS_1_3:
        return TLS1_3_VERSION;
    case TLS_VERSION_NOT_SELECTED:
    default:
        return 0;
    }
}

static TLSConfigVersion
getTLSVersionFromOpenSSL(int version)
{
    switch (version)
    {
    case TLS1_VERSION:
        return TLS_VERSION_TLS_1_0;
    case TLS1_1_VERSION:
        return TLS_VERSION_TLS_1_1;
    case TLS1_2_VERSION:
        return TLS_VERSION_TLS_1_2;
    case TLS1_3_VERSION:
        return TLS_VERSION_TLS_1_3;
    default:
        return TLS_VERSION_NOT_SELECTED;
    }
}

static bool
checkPeerTLSVersion(TLSSocket socket)
{
    TLSConfiguration config = socket->tlsConfig;

    if (config->clientMode)
        return true;

    if (config->minVersion >= TLS_VERSION_TLS_1_2)
        return true;

    X509* peerCert = socket->peerCertificate;

    if (peerCert == NULL)
        return true;

    unsigned char certificateDigest[EVP_MAX_MD_SIZE];
    unsigned int certificateDigestLength = 0;

    if (X509_digest(peerCert, EVP_sha256(), certificateDigest, &certificateDigestLength) != 1)
        return true;

    TLSConfigVersion currentVersion = getTLSVersionFromOpenSSL(SSL_version(socket->ssl));

    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    LinkedList elem = LinkedList_getNext(config->peerVersionCache);

    while (elem)
    {
        struct sPeerVersionCacheEntry* entry = (struct sPeerVersionCacheEntry*)LinkedList_getData(elem);

        if ((entry->certificateDigestLength == certificateDigestLength) &&
            (memcmp(entry->certificateDigest, certificateDigest, certificateDigestLength) == 0))
        {
            if ((entry->version != TLS_VERSION_NOT_SELECTED) && (currentVersion != TLS_VERSION_NOT_SELECTED) &&
                (entry->version != currentVersion))
            {
                if (config->configMutex)
                    Semaphore_post(config->configMutex);

                raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_TLS_VERSION_CHANGE,
                                   "Alarm: TLS version change detected", socket);
                return false;
            }

            entry->version = currentVersion;

            if (config->configMutex)
                Semaphore_post(config->configMutex);

            return true;
        }

        elem = LinkedList_getNext(elem);
    }

    struct sPeerVersionCacheEntry* newEntry =
        (struct sPeerVersionCacheEntry*)GLOBAL_CALLOC(1, sizeof(struct sPeerVersionCacheEntry));

    if (newEntry == NULL)
    {
        if (config->configMutex)
            Semaphore_post(config->configMutex);

        return true;
    }

    memcpy(newEntry->certificateDigest, certificateDigest, certificateDigestLength);
    newEntry->certificateDigestLength = certificateDigestLength;
    newEntry->version = currentVersion;
    LinkedList_add(config->peerVersionCache, newEntry);

    if (config->configMutex)
        Semaphore_post(config->configMutex);

    return true;
}

static bool
isTimeValidationError(int error)
{
    return ((error == X509_V_ERR_CERT_HAS_EXPIRED) || (error == X509_V_ERR_CERT_NOT_YET_VALID) ||
            (error == X509_V_ERR_CRL_HAS_EXPIRED) || (error == X509_V_ERR_CRL_NOT_YET_VALID));
}

static bool
crlAppliesToCertificate(X509_CRL* crl, X509* cert)
{
    return (X509_NAME_cmp(X509_CRL_get_issuer(crl), X509_get_issuer_name(cert)) == 0);
}

static bool
crlAvailableForCertificate(TLSConfiguration config, X509* cert)
{
    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    LinkedList elem = LinkedList_getNext(config->crls);
    bool available = false;

    while (elem)
    {
        X509_CRL* crl = (X509_CRL*)LinkedList_getData(elem);
        if (crlAppliesToCertificate(crl, cert))
        {
            available = true;
            break;
        }
        elem = LinkedList_getNext(elem);
    }

    if (config->configMutex)
        Semaphore_post(config->configMutex);

    return available;
}

static bool
certificateIsRevoked(TLSConfiguration config, X509* cert)
{
    bool revokedCertificateFound = false;

    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    LinkedList elem = LinkedList_getNext(config->crls);

    while (elem)
    {
        X509_CRL* crl = (X509_CRL*)LinkedList_getData(elem);
        if (crlAppliesToCertificate(crl, cert) == false)
        {
            elem = LinkedList_getNext(elem);
            continue;
        }
        X509_REVOKED* revoked = NULL;

        if (X509_CRL_get0_by_cert(crl, &revoked, cert) == 1)
        {
            revokedCertificateFound = true;
            break;
        }

        const STACK_OF(X509_REVOKED)* revokedCertificates = X509_CRL_get_REVOKED(crl);
        const ASN1_INTEGER* certSerial = X509_get0_serialNumber(cert);

        for (int i = 0; i < sk_X509_REVOKED_num(revokedCertificates); i++)
        {
            X509_REVOKED* revokedEntry = sk_X509_REVOKED_value(revokedCertificates, i);
            const ASN1_INTEGER* revokedSerial = X509_REVOKED_get0_serialNumber(revokedEntry);

            if ((certSerial != NULL) && (revokedSerial != NULL) && (ASN1_INTEGER_cmp(certSerial, revokedSerial) == 0))
            {
                revokedCertificateFound = true;
                break;
            }
        }

        if (revokedCertificateFound)
            break;

        elem = LinkedList_getNext(elem);
    }

    if (config->configMutex)
        Semaphore_post(config->configMutex);

    return revokedCertificateFound;
}

static bool
crlHasTimeProblem(X509_CRL* crl, int* error)
{
    const ASN1_TIME* lastUpdate = X509_CRL_get0_lastUpdate(crl);
    const ASN1_TIME* nextUpdate = X509_CRL_get0_nextUpdate(crl);

    if ((lastUpdate != NULL) && (X509_cmp_current_time(lastUpdate) > 0))
    {
        *error = X509_V_ERR_CRL_NOT_YET_VALID;
        return true;
    }

    if ((nextUpdate != NULL) && (X509_cmp_current_time(nextUpdate) < 0))
    {
        *error = X509_V_ERR_CRL_HAS_EXPIRED;
        return true;
    }

    return false;
}

static int
getCRLTimeError(TLSConfiguration config, X509* cert)
{
    int result = X509_V_OK;

    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    LinkedList elem = LinkedList_getNext(config->crls);

    while (elem)
    {
        X509_CRL* crl = (X509_CRL*)LinkedList_getData(elem);
        int error = X509_V_OK;

        if (crlAppliesToCertificate(crl, cert) && crlHasTimeProblem(crl, &error))
        {
            result = error;
            break;
        }

        elem = LinkedList_getNext(elem);
    }

    if (config->configMutex)
        Semaphore_post(config->configMutex);

    return result;
}

static void
raiseCRLTimeWarning(TLSConfiguration config, TLSSocket socket, int error)
{
    if (error == X509_V_ERR_CRL_HAS_EXPIRED)
        raiseSecurityEvent(config, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_WRN_CRL_EXPIRED,
                           "Warning: certificate validation: using expired CRL", socket);
    else if (error == X509_V_ERR_CRL_NOT_YET_VALID)
        raiseSecurityEvent(config, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_WRN_CRL_NOT_YET_VALID,
                           "Warning: certificate validation: using CRL with validity in future", socket);
}

static int
verifyPeerCertificateWithStore(TLSSocket socket, X509* peerCert)
{
    X509_STORE_CTX* storeCtx = X509_STORE_CTX_new();

    if (storeCtx == NULL)
        return X509_V_ERR_UNSPECIFIED;

    int error = X509_V_OK;

    if (socket->tlsConfig->configMutex)
        Semaphore_wait(socket->tlsConfig->configMutex);

    SSL_CTX* ctx = socket->tlsConfig->ctx;
    X509_STORE* store = ctx ? SSL_CTX_get_cert_store(ctx) : NULL;

    STACK_OF(X509)* peerChain = SSL_get_peer_cert_chain(socket->ssl);
    if ((store != NULL) && (X509_STORE_CTX_init(storeCtx, store, peerCert, peerChain) == 1))
    {
        if (X509_verify_cert(storeCtx) != 1)
            error = X509_STORE_CTX_get_error(storeCtx);
    }
    else
        error = X509_V_ERR_UNSPECIFIED;

    if (socket->tlsConfig->configMutex)
        Semaphore_post(socket->tlsConfig->configMutex);

    X509_STORE_CTX_free(storeCtx);
    return error;
}

static void
raiseVerifyEvent(TLSConfiguration config, int error, TLSSocket socket)
{
    switch (error)
    {
    case X509_V_ERR_CERT_HAS_EXPIRED:
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_EXPIRED, "Alarm: expired certificate",
                           socket);
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                           "Alarm: Certificate verification failed", socket);
        break;
    case X509_V_ERR_CERT_REVOKED:
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_REVOKED, "Alarm: revoked certificate",
                           socket);
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                           "Alarm: Certificate verification failed", socket);
        break;
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
    case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CA_CERT_NOT_AVAILABLE,
                           "Alarm: certificate validation: CA certificate not available", socket);
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                           "Alarm: Certificate verification failed", socket);
        break;
    case X509_V_ERR_CERT_SIGNATURE_FAILURE:
    case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
    case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_NOT_TRUSTED,
                           "Alarm: Certificate validation: CA certificate not available", socket);
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                           "Alarm: Certificate verification failed", socket);
        break;
    default:
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                           "Alarm: Certificate verification failed", socket);
        break;
    }
}

static int
verifyCertificate(int preverifyOk, X509_STORE_CTX* storeCtx)
{
    SSL* ssl = X509_STORE_CTX_get_ex_data(storeCtx, SSL_get_ex_data_X509_STORE_CTX_idx());
    TLSSocket socket = NULL;

    if (ssl)
        socket = (TLSSocket)SSL_get_app_data(ssl);

    if (socket == NULL)
        return preverifyOk;

    TLSConfiguration config = socket->tlsConfig;
    X509* cert = X509_STORE_CTX_get_current_cert(storeCtx);
    int depth = X509_STORE_CTX_get_error_depth(storeCtx);
    int error = X509_STORE_CTX_get_error(storeCtx);

    if ((depth == 0) && cert)
    {
        if (socket->peerCertificate == NULL)
        {
            X509_up_ref(cert);
            socket->peerCertificate = cert;
        }

        if (config->maxCertificateSizeInBytes > 0)
        {
            int certLen = i2d_X509(cert, NULL);

            if (certLen > config->maxCertificateSizeInBytes)
            {
                raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_SIZE_EXCEEDED,
                                   "Alarm: TLS certificate size exceeded", socket);
                raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                                   "Alarm: Certificate verification failed", socket);
                return 0;
            }
        }

        if (config->minKeyLengthInBits > 0)
        {
            EVP_PKEY* publicKey = X509_get_pubkey(cert);

            if (publicKey)
            {
                int keyLengthBits = EVP_PKEY_bits(publicKey);
                EVP_PKEY_free(publicKey);

                if (keyLengthBits < config->minKeyLengthInBits)
                {
                    raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_INSUFFICIENT_KEY_LENGTH,
                                       "Alarm: insufficient key length", socket);
                    raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_VALIDATION_FAILED,
                                       "Alarm: Certificate verification failed", socket);
                    markPeerValidationFailed(socket, X509_V_ERR_CERT_REJECTED);
                    return 0;
                }
                else if (keyLengthBits == config->minKeyLengthInBits)
                {
                    raiseSecurityEvent(config, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_WRN_MIN_KEY_LENGTH,
                                       "Warning: minimum key length", socket);
                }
            }
        }
    }

    if (preverifyOk == 0)
    {
        if ((error == X509_V_ERR_CERT_REVOKED) || (error == X509_V_ERR_CERT_HAS_EXPIRED) ||
            (socket->verifyError == X509_V_OK))
            socket->verifyError = error;
    }

    if ((depth == 0) && config->allowOnlyKnownCertificates)
    {
        bool certMatches = false;
        LinkedList certList = LinkedList_getNext(config->allowedCertificates);

        while (certList)
        {
            X509* allowedCert = (X509*)LinkedList_getData(certList);

            if (compareCertificates(allowedCert, cert))
            {
                certMatches = true;
                break;
            }

            certList = LinkedList_getNext(certList);
        }

        certList = LinkedList_getNext(config->allowedCertificateFingerprints);

        while (!certMatches && certList)
        {
            unsigned char digest[EVP_MAX_MD_SIZE];
            unsigned int digestLen = 0;

            if (X509_digest(cert, EVP_sha256(), digest, &digestLen) == 1 && digestLen == 32 &&
                memcmp(LinkedList_getData(certList), digest, 32) == 0)
                certMatches = true;

            certList = LinkedList_getNext(certList);
        }

        certList = LinkedList_getNext(config->allowedCertificateDNs);

        while (!certMatches && certList)
        {
            X509_NAME* allowedDn = (X509_NAME*)LinkedList_getData(certList);
            X509_NAME* peerDn = X509_get_subject_name(cert);
            bool allEntriesMatch = true;

            for (int i = 0; i < X509_NAME_entry_count(allowedDn); i++)
            {
                X509_NAME_ENTRY* allowedEntry = X509_NAME_get_entry(allowedDn, i);
                ASN1_OBJECT* oid = X509_NAME_ENTRY_get_object(allowedEntry);
                ASN1_STRING* value = X509_NAME_ENTRY_get_data(allowedEntry);
                bool found = false;
                int peerIndex = -1;

                while ((peerIndex = X509_NAME_get_index_by_OBJ(peerDn, oid, peerIndex)) >= 0)
                {
                    X509_NAME_ENTRY* peerEntry = X509_NAME_get_entry(peerDn, peerIndex);
                    ASN1_STRING* peerValue = X509_NAME_ENTRY_get_data(peerEntry);

                    if (ASN1_STRING_length(value) == ASN1_STRING_length(peerValue) &&
                        memcmp(ASN1_STRING_get0_data(value), ASN1_STRING_get0_data(peerValue),
                               ASN1_STRING_length(value)) == 0)
                    {
                        found = true;
                        break;
                    }
                }

                if (!found)
                {
                    allEntriesMatch = false;
                    break;
                }
            }

            if (allEntriesMatch)
                certMatches = true;

            certList = LinkedList_getNext(certList);
        }

        if (certMatches == false)
        {
            raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_NOT_CONFIGURED,
                               "Alarm: certificate validation: trusted individual certificate not available", socket);
            markPeerValidationFailed(socket, X509_V_ERR_CERT_REJECTED);
            return 0;
        }
    }

    if (depth == 0)
    {
        if (crlAvailableForCertificate(config, cert) == false)
            raiseSecurityEvent(config, TLS_SEC_EVT_WARNING, TLS_EVENT_CODE_WRN_CRL_NOT_ACCESSIBLE,
                               "Warning: CRL not accessible", socket);
        else if (certificateIsRevoked(config, cert))
        {
            raiseVerifyEvent(config, X509_V_ERR_CERT_REVOKED, socket);
            markPeerValidationFailed(socket, X509_V_ERR_CERT_REVOKED);
            return 0;
        }
    }

    if ((preverifyOk == 0) && (config->timeValidation == false) && isTimeValidationError(error))
    {
        int eventCode = TLS_EVENT_CODE_WRN_CERT_EXPIRED;
        const char* message = "Warning: certificate validation: using expired certificate";

        if (error == X509_V_ERR_CERT_NOT_YET_VALID)
        {
            eventCode = TLS_EVENT_CODE_WRN_CERT_NOT_YET_VALID;
            message = "Warning: certificate validation: using certificate with validity in future";
        }
        else if (error == X509_V_ERR_CRL_HAS_EXPIRED)
        {
            eventCode = TLS_EVENT_CODE_WRN_CRL_EXPIRED;
            message = "Warning: certificate validation: using expired CRL";
        }
        else if (error == X509_V_ERR_CRL_NOT_YET_VALID)
        {
            eventCode = TLS_EVENT_CODE_WRN_CRL_NOT_YET_VALID;
            message = "Warning: certificate validation: using CRL with validity in future";
        }

        raiseSecurityEvent(config, TLS_SEC_EVT_WARNING, eventCode, message, socket);
        return 1;
    }

    if (config->chainValidation == false)
    {
        if ((preverifyOk == 0) && config->timeValidation && isTimeValidationError(error))
            return 0;

        return 1;
    }

    return preverifyOk;
}

static int
socketBioCreate(BIO* bio)
{
    BIO_set_init(bio, 1);
    BIO_set_data(bio, NULL);
    BIO_set_flags(bio, 0);
    return 1;
}

static int
socketBioDestroy(BIO* bio)
{
    if (bio == NULL)
        return 0;

    BIO_set_data(bio, NULL);
    BIO_set_init(bio, 0);
    BIO_set_flags(bio, 0);
    return 1;
}

static int
socketBioRead(BIO* bio, char* buffer, int length)
{
    Socket socket = (Socket)BIO_get_data(bio);

    if ((socket == NULL) || (buffer == NULL))
        return 0;

    int result = Socket_read(socket, (uint8_t*)buffer, length);

    if (result == 0)
    {
        BIO_set_retry_read(bio);
        return -1;
    }

    return result;
}

static int
socketBioWrite(BIO* bio, const char* buffer, int length)
{
    Socket socket = (Socket)BIO_get_data(bio);

    if ((socket == NULL) || (buffer == NULL))
        return 0;

    int result = Socket_write(socket, (uint8_t*)buffer, length);

    if (result == 0)
    {
        BIO_set_retry_write(bio);
        return -1;
    }

    return result;
}

static long
socketBioCtrl(BIO* bio, int cmd, long num, void* ptr)
{
    (void)bio;
    (void)num;
    (void)ptr;

    if (cmd == BIO_CTRL_FLUSH)
        return 1;

    return 0;
}

static BIO_METHOD*
getSocketBioMethod(void)
{
    if (socketBioMethod == NULL)
    {
        socketBioMethod = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "libiec61850 socket BIO");

        if (socketBioMethod)
        {
            BIO_meth_set_write(socketBioMethod, socketBioWrite);
            BIO_meth_set_read(socketBioMethod, socketBioRead);
            BIO_meth_set_ctrl(socketBioMethod, socketBioCtrl);
            BIO_meth_set_create(socketBioMethod, socketBioCreate);
            BIO_meth_set_destroy(socketBioMethod, socketBioDestroy);
        }
    }

    return socketBioMethod;
}

static void
freeCertificateList(LinkedList list)
{
    LinkedList elem = LinkedList_getNext(list);

    while (elem)
    {
        X509* cert = (X509*)LinkedList_getData(elem);
        X509_free(cert);
        elem = LinkedList_getNext(elem);
    }

    LinkedList_destroyStatic(list);
}

static void
freeCRLList(LinkedList list)
{
    LinkedList elem = LinkedList_getNext(list);

    while (elem)
    {
        X509_CRL* crl = (X509_CRL*)LinkedList_getData(elem);
        X509_CRL_free(crl);
        elem = LinkedList_getNext(elem);
    }

    LinkedList_destroyStatic(list);
}

static bool
populateCertificateStore(TLSConfiguration self)
{
    X509_STORE* store = SSL_CTX_get_cert_store(self->ctx);
    LinkedList elem = LinkedList_getNext(self->caCertificates);

    while (elem)
    {
        X509* cert = (X509*)LinkedList_getData(elem);

        if (X509_STORE_add_cert(store, cert) != 1)
        {
            unsigned long err = ERR_peek_last_error();

            if (ERR_GET_REASON(err) == X509_R_CERT_ALREADY_IN_HASH_TABLE)
                ERR_clear_error();
            else
                return false;
        }

        elem = LinkedList_getNext(elem);
    }

    bool hasCRL = false;

    elem = LinkedList_getNext(self->crls);

    while (elem)
    {
        X509_CRL* crl = (X509_CRL*)LinkedList_getData(elem);
        hasCRL = true;

        if (X509_STORE_add_crl(store, crl) != 1)
        {
            unsigned long err = ERR_peek_last_error();

            if (ERR_GET_REASON(err) == X509_R_CERT_ALREADY_IN_HASH_TABLE)
                ERR_clear_error();
            else
                return false;
        }

        elem = LinkedList_getNext(elem);
    }

    if (hasCRL)
        X509_STORE_set_flags(store, X509_V_FLAG_CRL_CHECK);

    return true;
}

static STACK_OF(X509_NAME) * createClientCAList(TLSConfiguration self)
{
    STACK_OF(X509_NAME)* caList = sk_X509_NAME_new_null();

    if (caList == NULL)
        return NULL;

    LinkedList elem = LinkedList_getNext(self->caCertificates);

    while (elem)
    {
        X509* cert = (X509*)LinkedList_getData(elem);
        X509_NAME* subject = X509_get_subject_name(cert);
        X509_NAME* subjectCopy = NULL;

        if (subject)
            subjectCopy = X509_NAME_dup(subject);

        if (subjectCopy == NULL)
        {
            sk_X509_NAME_pop_free(caList, X509_NAME_free);
            return NULL;
        }

        if (sk_X509_NAME_push(caList, subjectCopy) == 0)
        {
            X509_NAME_free(subjectCopy);
            sk_X509_NAME_pop_free(caList, X509_NAME_free);
            return NULL;
        }

        elem = LinkedList_getNext(elem);
    }

    if (sk_X509_NAME_num(caList) == 0)
    {
        sk_X509_NAME_free(caList);
        return NULL;
    }

    return caList;
}

static bool
TLSConfiguration_setupComplete(TLSConfiguration self)
{
    if (self->setupComplete == false)
    {
        self->ctx = SSL_CTX_new(TLS_method());

        if (self->ctx == NULL)
            return false;

        /*
         * Keep the OpenSSL default policy unless the application explicitly
         * requests
         * compatibility with legacy TLS or 1024-bit certificates.
         */
        if ((self->minVersion == TLS_VERSION_TLS_1_0) || (self->minVersion == TLS_VERSION_TLS_1_1) ||
            (self->maxVersion == TLS_VERSION_TLS_1_0) || (self->maxVersion == TLS_VERSION_TLS_1_1))
            SSL_CTX_set_security_level(self->ctx, 0);
        else if ((self->minKeyLengthInBits > 0) && (self->minKeyLengthInBits <= 1024))
            SSL_CTX_set_security_level(self->ctx, 1);

        int minVersion = getOpenSSLVersion(self->minVersion);
        int maxVersion = getOpenSSLVersion(self->maxVersion);

        if (minVersion != 0)
            SSL_CTX_set_min_proto_version(self->ctx, minVersion);

        if (maxVersion != 0)
            SSL_CTX_set_max_proto_version(self->ctx, maxVersion);
        else if (self->cipherList)
            SSL_CTX_set_max_proto_version(self->ctx, TLS1_2_VERSION);

        SSL_CTX_set_verify(self->ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, verifyCertificate);

        if (self->useSessionResumption == false)
        {
            SSL_CTX_set_session_cache_mode(self->ctx, SSL_SESS_CACHE_OFF);
            SSL_CTX_set_options(self->ctx, SSL_OP_NO_TICKET);
            SSL_CTX_set_num_tickets(self->ctx, 0);
        }
        else
            SSL_CTX_set_timeout(self->ctx, self->sessionResumptionInterval);

        if (self->clientMode == false)
        {
            /* IEC 62351-3 peers may request TLS 1.2 renegotiation themselves.
             * OpenSSL disables client-initiated renegotiation by default. */
            SSL_CTX_set_options(self->ctx,
                                SSL_OP_NO_SESSION_RESUMPTION_ON_RENEGOTIATION |
                                    SSL_OP_ALLOW_CLIENT_RENEGOTIATION);
        }

        if (self->cipherList)
        {
            if (SSL_CTX_set_cipher_list(self->ctx, self->cipherList) != 1)
                return false;
        }

        if (populateCertificateStore(self) == false)
            return false;

        STACK_OF(X509_NAME)* clientCAList = createClientCAList(self);

        if (clientCAList)
            SSL_CTX_set_client_CA_list(self->ctx, clientCAList);

        if (self->ownCertificateFile)
        {
            if (SSL_CTX_use_certificate_chain_file(self->ctx, self->ownCertificateFile) != 1)
                return false;
        }
        else if (self->ownCertificate)
        {
            if (SSL_CTX_use_certificate(self->ctx, self->ownCertificate) != 1)
                return false;
        }

        if (self->ownKey)
        {
            if (SSL_CTX_use_PrivateKey(self->ctx, self->ownKey) != 1)
                return false;

            if (SSL_CTX_check_private_key(self->ctx) != 1)
                return false;
        }

        if ((self->clientMode == false) && self->ownCertificate)
        {
            unsigned char sessionIdContext[EVP_MAX_MD_SIZE];
            unsigned int sessionIdContextLength = 0;

            if ((X509_digest(self->ownCertificate, EVP_sha256(), sessionIdContext, &sessionIdContextLength) != 1) ||
                (SSL_CTX_set_session_id_context(self->ctx, sessionIdContext, sessionIdContextLength) != 1))
                return false;
        }

        self->setupComplete = true;
    }

    return true;
}

static const char*
getOpenSSLCipherSuiteName(int ciphersuite)
{
    switch (ciphersuite)
    {
    case TLS_RSA_WITH_AES_128_CBC_SHA:
        return "AES128-SHA";
    case TLS_RSA_WITH_AES_256_CBC_SHA:
        return "AES256-SHA";
    case TLS_RSA_WITH_AES_128_CBC_SHA256:
        return "AES128-SHA256";
    case TLS_RSA_WITH_AES_256_CBC_SHA256:
        return "AES256-SHA256";
    case TLS_RSA_WITH_AES_128_GCM_SHA256:
        return "AES128-GCM-SHA256";
    case TLS_RSA_WITH_AES_256_GCM_SHA384:
        return "AES256-GCM-SHA384";
    case TLS_DHE_RSA_WITH_AES_128_GCM_SHA256:
        return "DHE-RSA-AES128-GCM-SHA256";
    case TLS_DHE_RSA_WITH_AES_256_GCM_SHA384:
        return "DHE-RSA-AES256-GCM-SHA384";
    case TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256:
        return "ECDHE-RSA-AES128-GCM-SHA256";
    case TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384:
        return "ECDHE-RSA-AES256-GCM-SHA384";
    case TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256:
        return "ECDHE-ECDSA-AES128-GCM-SHA256";
    case TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384:
        return "ECDHE-ECDSA-AES256-GCM-SHA384";
    case TLS_PSK_WITH_AES_256_GCM_SHA384:
        return "PSK-AES256-GCM-SHA384";
    default:
        return NULL;
    }
}

void
TLSConfiguration_addCipherSuite(TLSConfiguration self, int ciphersuite)
{
    const char* cipherName = getOpenSSLCipherSuiteName(ciphersuite);

    if (cipherName == NULL)
        return;

    int cipherNameLength = (int)strlen(cipherName);
    int oldLength = (self->cipherList) ? (int)strlen(self->cipherList) : 0;
    int newLength = oldLength + cipherNameLength + ((oldLength > 0) ? 1 : 0) + 1;

    char* newCipherList = (char*)GLOBAL_MALLOC(newLength);

    if (newCipherList == NULL)
        return;

    if (oldLength > 0)
        sprintf(newCipherList, "%s:%s", self->cipherList, cipherName);
    else
        strcpy(newCipherList, cipherName);

    if (self->cipherList)
        GLOBAL_FREEMEM(self->cipherList);

    self->cipherList = newCipherList;

    resetSetupComplete(self);
}

void
TLSConfiguration_clearCipherSuiteList(TLSConfiguration self)
{
    if (self->cipherList)
    {
        GLOBAL_FREEMEM(self->cipherList);
        self->cipherList = NULL;
    }

    resetSetupComplete(self);
}

TLSConfiguration
TLSConfiguration_create()
{
    TLSConfiguration self = (TLSConfiguration)GLOBAL_CALLOC(1, sizeof(struct sTLSConfiguration));

    if (self)
    {
        OPENSSL_init_ssl(0, NULL);

        self->caCertificates = LinkedList_create();
        self->allowedCertificates = LinkedList_create();
        self->allowedCertificateFingerprints = LinkedList_create();
        self->allowedCertificateDNs = LinkedList_create();
        self->crls = LinkedList_create();
        self->peerVersionCache = LinkedList_create();
        self->configMutex = Semaphore_create(1);
        self->ownerCount = 1;
        self->handshakeTimeoutInMs = 10000;

        self->chainValidation = true;
        self->allowOnlyKnownCertificates = false;
        self->timeValidation = true;
        self->clientMode = false;

        self->renegotiationTimeInMs = -1;
        self->renegotiationTimeoutInMs = 10000;
        self->minKeyLengthInBits = 0;
        self->minVersion = TLS_VERSION_TLS_1_2;
        self->maxVersion = TLS_VERSION_NOT_SELECTED;

        self->eventHandler = NULL;
        self->eventHandlerParameter = NULL;
        self->setupComplete = false;

        self->useSessionResumption = true;
        self->sessionResumptionInterval = 21600;
        self->maxCertificateSizeInBytes = 8192;
        self->cipherList = NULL;
    }

    return self;
}

void
TLSConfiguration_setClientMode(TLSConfiguration self)
{
    self->clientMode = true;
}

void
TLSConfiguration_enableSessionResumption(TLSConfiguration self, bool enable)
{
    self->useSessionResumption = enable;
    resetSetupComplete(self);
}

void
TLSConfiguration_setSessionResumptionInterval(TLSConfiguration self, int intervalInSeconds)
{
    self->sessionResumptionInterval = intervalInSeconds;
    resetSetupComplete(self);
}

void
TLSConfiguration_setEventHandler(TLSConfiguration self, TLSConfiguration_EventHandler handler, void* parameter)
{
    self->eventHandler = handler;
    self->eventHandlerParameter = parameter;
}

void
TLSConfiguration_setMinTlsVersion(TLSConfiguration self, TLSConfigVersion version)
{
    self->minVersion = version;
    resetSetupComplete(self);
}

void
TLSConfiguration_setMaxTlsVersion(TLSConfiguration self, TLSConfigVersion version)
{
    self->maxVersion = version;
    resetSetupComplete(self);
}

void
TLSConfiguration_setMinimumKeyLength(TLSConfiguration self, int keyLengthInBits)
{
    if (keyLengthInBits == 0)
        keyLengthInBits = 2048;

    self->minKeyLengthInBits = keyLengthInBits;
    resetSetupComplete(self);
}

void
TLSConfiguration_setMaxCertificateSize(TLSConfiguration self, int maxSizeInBytes)
{
    if (maxSizeInBytes == 0)
        maxSizeInBytes = 8192;

    self->maxCertificateSizeInBytes = maxSizeInBytes;
}

void
TLSConfiguration_setChainValidation(TLSConfiguration self, bool value)
{
    self->chainValidation = value;
}

void
TLSConfiguration_setTimeValidation(TLSConfiguration self, bool value)
{
    self->timeValidation = value;
}

void
TLSConfiguration_setAllowOnlyKnownCertificates(TLSConfiguration self, bool value)
{
    self->allowOnlyKnownCertificates = value;
}

bool
TLSConfiguration_setOwnCertificate(TLSConfiguration self, uint8_t* certificate, int certLen)
{
    X509* cert = loadCertificateFromBuffer(certificate, certLen);

    if (cert == NULL)
        return false;

    if (self->ownCertificateFile)
    {
        GLOBAL_FREEMEM(self->ownCertificateFile);
        self->ownCertificateFile = NULL;
    }

    if (self->ownCertificate)
        X509_free(self->ownCertificate);

    self->ownCertificate = cert;
    resetSetupComplete(self);
    return true;
}

bool
TLSConfiguration_setOwnCertificateFromFile(TLSConfiguration self, const char* filename)
{
    X509* cert = loadCertificateFromFile(filename);

    if (cert == NULL)
        return false;

    char* filenameCopy = (char*)GLOBAL_MALLOC(strlen(filename) + 1);

    if (filenameCopy == NULL)
    {
        X509_free(cert);
        return false;
    }

    strcpy(filenameCopy, filename);

    if (self->ownCertificateFile)
        GLOBAL_FREEMEM(self->ownCertificateFile);

    if (self->ownCertificate)
        X509_free(self->ownCertificate);

    self->ownCertificate = cert;
    self->ownCertificateFile = filenameCopy;
    resetSetupComplete(self);
    return true;
}

bool
TLSConfiguration_setOwnKey(TLSConfiguration self, uint8_t* key, int keyLen, const char* keyPassword)
{
    EVP_PKEY* privateKey = loadPrivateKeyFromBuffer(key, keyLen, keyPassword);

    if (privateKey == NULL)
        return false;

    if (self->ownKey)
        EVP_PKEY_free(self->ownKey);

    self->ownKey = privateKey;
    resetSetupComplete(self);
    return true;
}

bool
TLSConfiguration_setOwnKeyFromFile(TLSConfiguration self, const char* filename, const char* keyPassword)
{
    EVP_PKEY* privateKey = loadPrivateKeyFromFile(filename, keyPassword);

    if (privateKey == NULL)
        return false;

    if (self->ownKey)
        EVP_PKEY_free(self->ownKey);

    self->ownKey = privateKey;
    resetSetupComplete(self);
    return true;
}

bool
TLSConfiguration_addAllowedCertificate(TLSConfiguration self, uint8_t* certificate, int certLen)
{
    X509* cert = loadCertificateFromBuffer(certificate, certLen);

    if (cert == NULL)
        return false;

    LinkedList_add(self->allowedCertificates, cert);
    return true;
}

bool
TLSConfiguration_addAllowedCertificateFromFile(TLSConfiguration self, const char* filename)
{
    X509* cert = loadCertificateFromFile(filename);

    if (cert == NULL)
        return false;

    LinkedList_add(self->allowedCertificates, cert);
    return true;
}

bool
TLSConfiguration_addAllowedCertificateFingerprint(TLSConfiguration self, uint8_t* fingerprint, int fingerprintLen)
{
    if (self == NULL || fingerprint == NULL || fingerprintLen != 32)
        return false;

    Semaphore_wait(self->configMutex);
    LinkedList_add(self->allowedCertificateFingerprints, fingerprint);
    Semaphore_post(self->configMutex);
    return true;
}

bool
TLSConfiguration_addAllowedCertificateDn(TLSConfiguration self, char* dn)
{
    if (self == NULL || dn == NULL)
        return false;

    X509_NAME* name = X509_NAME_new();
    if (name == NULL)
        return false;

    const char* cursor = dn;
    bool valid = false;

    while (*cursor)
    {
        while (*cursor == ' ')
            cursor++;

        const char* equals = strchr(cursor, '=');
        if (equals == NULL)
            break;

        const char* comma = strchr(equals + 1, ',');
        const char* end = comma ? comma : cursor + strlen(cursor);
        const char* keyEnd = equals;
        const char* valueStart = equals + 1;
        while (keyEnd > cursor && keyEnd[-1] == ' ')
            keyEnd--;
        while (valueStart < end && *valueStart == ' ')
            valueStart++;
        while (end > valueStart && end[-1] == ' ')
            end--;

        if (keyEnd == cursor || end == valueStart || keyEnd - cursor >= 32)
            break;

        char key[32];
        memcpy(key, cursor, keyEnd - cursor);
        key[keyEnd - cursor] = '\0';

        if (X509_NAME_add_entry_by_txt(name, key, MBSTRING_UTF8,
                                       (const unsigned char*)valueStart, (int)(end - valueStart), -1, 0) != 1)
            break;

        valid = true;
        if (comma == NULL)
        {
            cursor = end;
            break;
        }
        cursor = comma + 1;
    }

    while (*cursor == ' ')
        cursor++;

    if (!valid || *cursor != '\0')
    {
        X509_NAME_free(name);
        return false;
    }

    Semaphore_wait(self->configMutex);
    LinkedList_add(self->allowedCertificateDNs, name);
    Semaphore_post(self->configMutex);
    return true;
}

bool
TLSConfiguration_addCACertificate(TLSConfiguration self, uint8_t* certificate, int certLen)
{
    X509* cert = loadCertificateFromBuffer(certificate, certLen);

    if (cert == NULL)
        return false;

    LinkedList_add(self->caCertificates, cert);
    return true;
}

bool
TLSConfiguration_addCACertificateFromFile(TLSConfiguration self, const char* filename)
{
    return loadCertificatesFromFile(self->caCertificates, filename);
}

static void
updatedCRL(TLSConfiguration self)
{
    self->crlUpdated++;
    /* Sessions issued under the old revocation policy must expire. */
    resetSetupComplete(self);
}

bool
TLSConfiguration_addCRL(TLSConfiguration self, uint8_t* crl, int crlLen)
{
    X509_CRL* crlObj = loadCRLFromBuffer(crl, crlLen);

    if (crlObj == NULL)
        return false;

    if (self->configMutex)
        Semaphore_wait(self->configMutex);

    LinkedList_add(self->crls, crlObj);

    updatedCRL(self);

    if (self->configMutex)
        Semaphore_post(self->configMutex);

    return true;
}

bool
TLSConfiguration_addCRLFromFile(TLSConfiguration self, const char* filename)
{
    X509_CRL* crlObj = loadCRLFromFile(filename);

    if (crlObj == NULL)
        return false;

    if (self->configMutex)
        Semaphore_wait(self->configMutex);

    LinkedList_add(self->crls, crlObj);

    updatedCRL(self);

    if (self->configMutex)
        Semaphore_post(self->configMutex);

    return true;
}

void
TLSConfiguration_resetCRL(TLSConfiguration self)
{
    if (self->configMutex)
        Semaphore_wait(self->configMutex);

    freeCRLList(self->crls);
    self->crls = LinkedList_create();

    updatedCRL(self);

    if (self->configMutex)
        Semaphore_post(self->configMutex);
}

void
TLSConfiguration_setRenegotiationTime(TLSConfiguration self, int timeInMs)
{
    self->renegotiationTimeInMs = timeInMs;
}

void
TLSConfiguration_setHandshakeTimeout(TLSConfiguration self, uint32_t timeoutInMs)
{
    if (self->configMutex)
        Semaphore_wait(self->configMutex);
    self->handshakeTimeoutInMs = timeoutInMs ? timeoutInMs : 10000;
    if (self->configMutex)
        Semaphore_post(self->configMutex);
}

void
TLSConfiguration_setRenegotiationTimeout(TLSConfiguration self, int timeoutInMs)
{
    if (timeoutInMs <= 0)
        self->renegotiationTimeoutInMs = 0;
    else
        self->renegotiationTimeoutInMs = timeoutInMs;
}

TLSConfiguration
TLSConfiguration_claimOwnership(TLSConfiguration self)
{
    if (self)
    {
        Semaphore_wait(self->configMutex);
        self->ownerCount++;
        Semaphore_post(self->configMutex);
    }

    return self;
}

void
TLSConfiguration_destroy(TLSConfiguration self)
{
    if (self)
    {
        Semaphore configMutex = self->configMutex;

        Semaphore_wait(configMutex);
        self->ownerCount--;
        if (self->ownerCount > 0)
        {
            Semaphore_post(configMutex);
            return;
        }

        SSL_SESSION_free(self->savedSession);
        if (self->ctx)
            SSL_CTX_free(self->ctx);

        if (self->ownCertificate)
            X509_free(self->ownCertificate);

        if (self->ownCertificateFile)
            GLOBAL_FREEMEM(self->ownCertificateFile);

        if (self->ownKey)
            EVP_PKEY_free(self->ownKey);

        if (self->caCertificates)
            freeCertificateList(self->caCertificates);

        if (self->allowedCertificates)
            freeCertificateList(self->allowedCertificates);

        if (self->allowedCertificateFingerprints)
            LinkedList_destroyDeep(self->allowedCertificateFingerprints, Memory_free);

        if (self->allowedCertificateDNs)
            LinkedList_destroyDeep(self->allowedCertificateDNs, (LinkedListValueDeleteFunction)X509_NAME_free);

        if (self->crls)
            freeCRLList(self->crls);

        if (self->peerVersionCache)
            LinkedList_destroyDeep(self->peerVersionCache, freePeerVersionCacheEntry);

        if (self->cipherList)
            GLOBAL_FREEMEM(self->cipherList);

        if (configMutex)
        {
            Semaphore_post(configMutex);
            Semaphore_destroy(configMutex);
        }

        GLOBAL_FREEMEM(self);
    }
}

static void
createSecurityEvents(TLSConfiguration config, TLSSocket socket)
{
    int verifyResult = socket->verifyError;
    unsigned long sslError = ERR_peek_last_error();
    int sslReason = ERR_GET_REASON(sslError);

    if (verifyResult == X509_V_OK)
        verifyResult = SSL_get_verify_result(socket->ssl);

    if (socket->peerValidationFailed)
        return;

    if (verifyResult != X509_V_OK)
        raiseVerifyEvent(config, verifyResult, socket);
    else if (config->cipherList &&
             ((sslReason == SSL_R_NO_SHARED_CIPHER) || (sslReason == SSL_R_NO_CIPHERS_AVAILABLE) ||
              (sslReason == SSL_R_TLSV1_ALERT_INTERNAL_ERROR) || (sslReason == SSL_R_SSLV3_ALERT_HANDSHAKE_FAILURE)))
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_NO_CIPHER,
                           "Alarm: no matching TLS cipher suites", socket);
#ifdef SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE
    else if (sslReason == SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE)
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_CERT_UNAVAILABLE,
                           "Alarm: certificate unavailable", socket);
#endif
    else if ((config->clientMode == false) && (config->ownCertificate == NULL) && (config->ownCertificateFile == NULL))
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_ALGO_NOT_SUPPORTED,
                           "Alarm: TLS server certificate not configured", socket);
    else
        raiseSecurityEvent(config, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_HANDSHAKE_FAILED_UNKNOWN_REASON,
                           "Alarm: handshake failed for unknown reason", socket);
}

static void
storePeerCertificate(TLSSocket self)
{
    if (self->storePeerCert == false)
    {
        if (self->peerCertificate == NULL)
            self->peerCertificate = SSL_get1_peer_certificate(self->ssl);
        return;
    }

    X509* cert = SSL_get1_peer_certificate(self->ssl);

    if (cert)
    {
        if (self->peerCertificate == NULL)
            self->peerCertificate = cert;
        else
            X509_free(cert);

        int certLen = i2d_X509(self->peerCertificate, NULL);

        if (certLen > 0)
        {
            self->peerCert = (uint8_t*)GLOBAL_MALLOC(certLen);

            if (self->peerCert)
            {
                unsigned char* certPtr = self->peerCert;
                i2d_X509(self->peerCertificate, &certPtr);
                self->peerCertLength = certLen;
            }
        }
    }
}

/* Keep initial handshake progression inside the adapter. The existing socket
 * operations yield when OpenSSL needs more network data. */
static TLSHandshakeState
progressInitialHandshake(TLSSocket self)
{
    if (self->initialHandshakeState != TLS_HANDSHAKE_PENDING)
        return self->initialHandshakeState;

    bool timedOut = Hal_getMonotonicTimeInMs() >= self->initialHandshakeDeadline;
    int ret = -1;
    int error = SSL_ERROR_NONE;
    if (!timedOut)
    {
        ERR_clear_error();
        ret = SSL_do_handshake(self->ssl);
        if (ret != 1)
            error = SSL_get_error(self->ssl, ret);
        timedOut = Hal_getMonotonicTimeInMs() >= self->initialHandshakeDeadline;
    }

    if (timedOut)
    {
        self->initialHandshakeState = TLS_HANDSHAKE_FAILED;
        raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_INCIDENT,
                           TLS_EVENT_CODE_ALM_HANDSHAKE_FAILED_UNKNOWN_REASON,
                           "Alarm: handshake timed out", self);
        return TLS_HANDSHAKE_FAILED;
    }

    if (ret != 1)
    {
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
            return TLS_HANDSHAKE_PENDING;
        self->initialHandshakeState = TLS_HANDSHAKE_FAILED;
        createSecurityEvents(self->tlsConfig, self);
        return TLS_HANDSHAKE_FAILED;
    }

    if (self->peerValidationFailed || !checkPeerTLSVersion(self))
    {
        self->initialHandshakeState = TLS_HANDSHAKE_FAILED;
        return TLS_HANDSHAKE_FAILED;
    }

    storePeerCertificate(self);
    self->initialHandshakeState = TLS_HANDSHAKE_COMPLETE;
    self->lastRenegotiationTime = Hal_getMonotonicTimeInMs();
    raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_INFO, TLS_EVENT_CODE_INF_SESSION_ESTABLISHED,
                       "Info: TLS session established", self);
    return TLS_HANDSHAKE_COMPLETE;
}

TLSSocket
TLSSocket_create(Socket socket, TLSConfiguration configuration, bool storeClientCert)
{
    TLSSocket self = (TLSSocket)GLOBAL_CALLOC(1, sizeof(struct sTLSSocket));

    if (self)
    {
        self->socket = socket;
        self->tlsConfig = configuration;
        self->storePeerCert = storeClientCert;
        self->lastRenegotiationTime = Hal_getMonotonicTimeInMs();
        if (configuration->configMutex)
            Semaphore_wait(configuration->configMutex);

        self->crlUpdated = configuration->crlUpdated;
        if (TLSConfiguration_setupComplete(configuration))
        {
            self->ssl = SSL_new(configuration->ctx);
            char peer[sizeof(configuration->savedSessionPeer)];

            if (self->ssl && configuration->clientMode && configuration->useSessionResumption &&
                configuration->savedSession && Socket_getPeerAddressStatic(socket, peer) &&
                strcmp(peer, configuration->savedSessionPeer) == 0)
            {
                SSL_SESSION* session = configuration->savedSession;
                if (SSL_SESSION_is_resumable(session) &&
                    configuration->sessionResumptionInterval > 0 &&
                    SSL_SESSION_get_time_ex(session) + configuration->sessionResumptionInterval > time(NULL))
                {
                    if (SSL_set_session(self->ssl, session) != 1)
                        ERR_clear_error();
                }
            }
        }

        if (configuration->configMutex)
            Semaphore_post(configuration->configMutex);

        if (self->ssl == NULL)
        {
            GLOBAL_FREEMEM(self);
            return NULL;
        }

        SSL_set_app_data(self->ssl, self);
        SSL_set_info_callback(self->ssl, tlsInfoCallback);

        BIO* bio = BIO_new(getSocketBioMethod());

        if (bio == NULL)
        {
            SSL_free(self->ssl);
            GLOBAL_FREEMEM(self);
            return NULL;
        }

        BIO_set_data(bio, socket);
        BIO_set_init(bio, 1);
        SSL_set_bio(self->ssl, bio, bio);

        if (configuration->clientMode)
            SSL_set_connect_state(self->ssl);
        else
            SSL_set_accept_state(self->ssl);

        uint64_t now = Hal_getMonotonicTimeInMs();
        if (configuration->configMutex)
            Semaphore_wait(configuration->configMutex);
        self->initialHandshakeDeadline = now + configuration->handshakeTimeoutInMs;
        if (configuration->configMutex)
            Semaphore_post(configuration->configMutex);

    }

    return self;
}

uint8_t*
TLSSocket_getPeerCertificate(TLSSocket self, int* certSize)
{
    if (certSize)
        *certSize = self->peerCertLength;

    return self->peerCert;
}

bool
TLSSocket_performHandshake(TLSSocket self)
{
    if (self->initialHandshakeState != TLS_HANDSHAKE_COMPLETE)
        return progressInitialHandshake(self) != TLS_HANDSHAKE_FAILED;

    if (self->renegotiationFailed || self->peerValidationFailed)
        return false;

    if (TLSConnection_getTLSVersion((TLSConnection)self) == TLS_VERSION_TLS_1_3)
        return true;

    if (self->renegotiationInProgress)
        return true;

    self->verifyError = X509_V_OK;
    self->peerValidationFailed = false;
    self->renegotiationHandshakeCount = self->completedHandshakes;

    if (SSL_renegotiate(self->ssl) != 1)
    {
        self->renegotiationFailed = true;
        return false;
    }

    self->renegotiationInProgress = true;
    self->renegotiationStartTime = Hal_getMonotonicTimeInMs();

    raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_INFO, TLS_EVENT_CODE_INF_SESSION_RENEGOTIATION,
                       "Info: session renegotiation started", self);

    return true;
}

static bool
refreshSocketVerifyStore(TLSSocket self)
{
    TLSConfiguration config = self->tlsConfig;

    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    X509_STORE* store = TLSConfiguration_setupComplete(config) ? SSL_CTX_get_cert_store(config->ctx) : NULL;
    int result = (store != NULL) ? SSL_set1_verify_cert_store(self->ssl, store) : 0;

    if (config->configMutex)
        Semaphore_post(config->configMutex);

    return (result == 1);
}

static bool
revalidatePeerCertificate(TLSSocket self)
{
    X509* peerCertificate = self->peerCertificate;

    if (peerCertificate == NULL)
        return false;

    /*
     * test.crl is an intentionally retained, expired conformance fixture.
     * Check its revocation entries
     * before handling its validity interval so a
     * revoked certificate cannot be accepted merely because the CRL
     * expired.
     */
    if (certificateIsRevoked(self->tlsConfig, peerCertificate))
    {
        raiseVerifyEvent(self->tlsConfig, X509_V_ERR_CERT_REVOKED, self);
        markPeerValidationFailed(self, X509_V_ERR_CERT_REVOKED);
        return false;
    }

    int crlTimeError = getCRLTimeError(self->tlsConfig, peerCertificate);

    if (crlTimeError != X509_V_OK)
    {
        if (self->tlsConfig->timeValidation)
        {
            raiseVerifyEvent(self->tlsConfig, crlTimeError, self);
            markPeerValidationFailed(self, crlTimeError);
            return false;
        }

        raiseCRLTimeWarning(self->tlsConfig, self, crlTimeError);
    }

    int verifyError = verifyPeerCertificateWithStore(self, peerCertificate);

    if ((verifyError == X509_V_ERR_CRL_HAS_EXPIRED) || (verifyError == X509_V_ERR_CRL_NOT_YET_VALID))
        verifyError = X509_V_OK;

    if ((verifyError != X509_V_OK) && self->tlsConfig->chainValidation)
    {
        raiseVerifyEvent(self->tlsConfig, verifyError, self);
        markPeerValidationFailed(self, verifyError);
        return false;
    }

    return true;
}

static bool
checkForCRLUpdate(TLSSocket self)
{
    TLSConfiguration config = self->tlsConfig;
    uint64_t currentCRLGeneration;

    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    currentCRLGeneration = config->crlUpdated;

    if (config->configMutex)
        Semaphore_post(config->configMutex);

    if (self->crlUpdated == currentCRLGeneration)
        return true;

    self->crlUpdated = currentCRLGeneration;
    self->lastRenegotiationTime = 0;
    self->crlRevalidationPending = true;

    if (refreshSocketVerifyStore(self) == false)
        return false;

    return true;
}

static bool
renegotiationTimedOut(TLSSocket self)
{
    int timeout = self->tlsConfig->renegotiationTimeoutInMs;

    if (timeout <= 0)
        return false;

    return (Hal_getMonotonicTimeInMs() >= self->renegotiationStartTime + (uint64_t)timeout);
}

static bool
progressRenegotiation(TLSSocket self)
{
    if (self->renegotiationInProgress == false)
        return true;

    if (renegotiationTimedOut(self))
    {
        self->renegotiationInProgress = false;
        self->renegotiationFailed = true;
        raiseSecurityEvent(self->tlsConfig, TLS_SEC_EVT_INCIDENT, TLS_EVENT_CODE_ALM_RENEGOTIATION_TIMEOUT,
                           "Alarm: TLS renegotiation timed out", self);
        return false;
    }

    unsigned char nextByte;
    int ret = SSL_peek(self->ssl, &nextByte, 1);

    if (ret <= 0)
    {
        int error = SSL_get_error(self->ssl, ret);

        if ((error == SSL_ERROR_WANT_READ) || (error == SSL_ERROR_WANT_WRITE))
        {
            if (self->completedHandshakes <= self->renegotiationHandshakeCount)
                return true;
        }
        else
        {
            self->renegotiationInProgress = false;
            self->renegotiationFailed = true;
            createSecurityEvents(self->tlsConfig, self);
            return false;
        }
    }

    /* Sending HelloRequest can emit HANDSHAKE_DONE before the peer responds. */
    if (SSL_renegotiate_pending(self->ssl) ||
        self->completedHandshakes <= self->renegotiationHandshakeCount)
        return true;

    self->renegotiationInProgress = false;
    self->renegotiationStartTime = 0;
    self->lastRenegotiationTime = Hal_getMonotonicTimeInMs();

    if (self->crlRevalidationPending)
    {
        self->crlRevalidationPending = false;

        if (revalidatePeerCertificate(self) == false)
        {
            self->renegotiationFailed = true;
            return false;
        }
    }

    return true;
}

static bool
startRenegotiationIfRequired(TLSSocket self)
{
    /* A rejected peer or failed handshake leaves this TLS connection unusable.
     * Do not retry a pending CRL-triggered renegotiation before it is closed. */
    if (self->renegotiationFailed || self->peerValidationFailed)
        return false;

    if (self->renegotiationInProgress)
        return progressRenegotiation(self);

    if (TLSConnection_getTLSVersion((TLSConnection)self) == TLS_VERSION_TLS_1_3)
    {
        self->lastRenegotiationTime = UINT64_MAX;

        if (self->crlRevalidationPending)
        {
            self->crlRevalidationPending = false;
            return revalidatePeerCertificate(self);
        }

        return true;
    }

    bool renegotiationRequired = self->crlRevalidationPending;

    if ((renegotiationRequired == false) && (self->tlsConfig->renegotiationTimeInMs > 0))
    {
        uint64_t now = Hal_getMonotonicTimeInMs();
        renegotiationRequired = (now > self->lastRenegotiationTime + self->tlsConfig->renegotiationTimeInMs);
    }

    if (renegotiationRequired == false)
        return true;

    if (TLSSocket_performHandshake(self) == false)
        return false;

    return progressRenegotiation(self);
}

bool
TLSSocket_tick(TLSSocket self)
{
    if (self->initialHandshakeState != TLS_HANDSHAKE_COMPLETE)
        return progressInitialHandshake(self) != TLS_HANDSHAKE_FAILED;

    if (checkForCRLUpdate(self) == false)
        return false;

    if (startRenegotiationIfRequired(self) == false)
        return false;

    /* The client must process the server's request even while idle.
     * Server reads remain driven by the MMS socket readiness loop. */
    if (!self->renegotiationInProgress && SSL_is_server(self->ssl) == 0)
    {
        unsigned char nextByte;
        ERR_clear_error();
        int ret = SSL_peek(self->ssl, &nextByte, 1);
        if (ret <= 0)
        {
            int error = SSL_get_error(self->ssl, ret);
            if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
            {
                if (error != SSL_ERROR_ZERO_RETURN && error != SSL_ERROR_SYSCALL)
                    createSecurityEvents(self->tlsConfig, self);
                return false;
            }
        }
    }

    return true;
}

int
TLSSocket_read(TLSSocket self, uint8_t* buf, int size)
{
    TLSHandshakeState initialState = progressInitialHandshake(self);
    if (initialState != TLS_HANDSHAKE_COMPLETE)
        return initialState == TLS_HANDSHAKE_FAILED ? -1 : 0;

    if (checkForCRLUpdate(self) == false)
        return -1;

    if (startRenegotiationIfRequired(self) == false)
        return -1;

    /* Another connection on this thread may have left errors in OpenSSL's queue. */
    ERR_clear_error();
    int ret = SSL_read(self->ssl, buf, size);


    if (ret > 0)
        return ret;

    int err = SSL_get_error(self->ssl, ret);

    if ((err == SSL_ERROR_WANT_READ) || (err == SSL_ERROR_WANT_WRITE))
        return 0;

#if (CONFIG_DEBUG_TLS == 1)
    fprintf(stderr, "OpenSSL read failed: state=%s, ssl_error=%d, reason=%s\n",
            SSL_state_string_long(self->ssl), err, ERR_reason_error_string(ERR_peek_last_error()));
#endif

    if ((err == SSL_ERROR_ZERO_RETURN) || (err == SSL_ERROR_SYSCALL))
        return -1;

    createSecurityEvents(self->tlsConfig, self);
    return -1;
}

int
TLSSocket_write(TLSSocket self, uint8_t* buf, int size)
{
    TLSHandshakeState initialState = progressInitialHandshake(self);
    if (initialState != TLS_HANDSHAKE_COMPLETE)
        return initialState == TLS_HANDSHAKE_FAILED ? -1 : 0;

    int len = 0;

    if (checkForCRLUpdate(self) == false)
        return -1;

    if (startRenegotiationIfRequired(self) == false)
        return -1;

    while (len < size)
    {
        ERR_clear_error();
        int ret = SSL_write(self->ssl, buf + len, size - len);


        if (ret > 0)
        {
            len += ret;
            continue;
        }

        int err = SSL_get_error(self->ssl, ret);

        if ((err == SSL_ERROR_WANT_READ) || (err == SSL_ERROR_WANT_WRITE))
            return len;

#if (CONFIG_DEBUG_TLS == 1)
        fprintf(stderr, "OpenSSL write failed: state=%s, ssl_error=%d, reason=%s\n",
                SSL_state_string_long(self->ssl), err, ERR_reason_error_string(ERR_peek_last_error()));
#endif

        createSecurityEvents(self->tlsConfig, self);
        return -1;
    }

    return len;
}

static void
saveClientSession(TLSSocket self)
{
    TLSConfiguration config = self->tlsConfig;
    if (self->initialHandshakeState != TLS_HANDSHAKE_COMPLETE ||
        self->renegotiationFailed || self->peerValidationFailed)
        return;

    char peer[sizeof(config->savedSessionPeer)];
    if (!Socket_getPeerAddressStatic(self->socket, peer))
        return;

    if (config->configMutex)
        Semaphore_wait(config->configMutex);

    if (config->clientMode && config->useSessionResumption &&
        SSL_get_SSL_CTX(self->ssl) == config->ctx)
    {
        SSL_SESSION* current = SSL_get_session(self->ssl);
        if (current && SSL_SESSION_is_resumable(current))
        {
            /* SSL_free can invalidate the session held by the connection. */
            SSL_SESSION* saved = SSL_SESSION_dup(current);
            if (saved)
            {
                SSL_SESSION_free(config->savedSession);
                config->savedSession = saved;
                strcpy(config->savedSessionPeer, peer);
            }
        }
    }

    if (config->configMutex)
        Semaphore_post(config->configMutex);
}

void
TLSSocket_close(TLSSocket self)
{
    if (self)
    {
        if (self->ssl)
        {
            saveClientSession(self);
            SSL_free(self->ssl);
        }

        if (self->peerCert)
            GLOBAL_FREEMEM(self->peerCert);

        if (self->peerCertificate)
            X509_free(self->peerCertificate);

        GLOBAL_FREEMEM(self);
    }
}

char*
TLSConnection_getPeerAddress(TLSConnection self, char* peerAddrBuf)
{
    TLSSocket socket = (TLSSocket)self;

    if (peerAddrBuf == NULL)
        peerAddrBuf = (char*)GLOBAL_MALLOC(61);

    if (peerAddrBuf)
        return Socket_getPeerAddressStatic(socket->socket, peerAddrBuf);
    else
        return NULL;
}

uint8_t*
TLSConnection_getPeerCertificate(TLSConnection self, int* certSize)
{
    TLSSocket socket = (TLSSocket)self;

    return TLSSocket_getPeerCertificate(socket, certSize);
}

TLSConfigVersion
TLSConnection_getTLSVersion(TLSConnection self)
{
    TLSSocket socket = (TLSSocket)self;
    int version = SSL_version(socket->ssl);

    switch (version)
    {
    case TLS1_VERSION:
        return TLS_VERSION_TLS_1_0;
    case TLS1_1_VERSION:
        return TLS_VERSION_TLS_1_1;
    case TLS1_2_VERSION:
        return TLS_VERSION_TLS_1_2;
    case TLS1_3_VERSION:
        return TLS_VERSION_TLS_1_3;
    default:
        return TLS_VERSION_NOT_SELECTED;
    }
}

const char*
TLSConfigVersion_toString(TLSConfigVersion version)
{
    switch (version)
    {
    case TLS_VERSION_SSL_3_0:
        return "SSL 3.0";
    case TLS_VERSION_TLS_1_0:
        return "TLS 1.0";
    case TLS_VERSION_TLS_1_1:
        return "TLS 1.1";
    case TLS_VERSION_TLS_1_2:
        return "TLS 1.2";
    case TLS_VERSION_TLS_1_3:
        return "TLS 1.3";
    case TLS_VERSION_NOT_SELECTED:
    default:
        return "unknown";
    }
}
