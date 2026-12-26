/* src/sha256.h — empreinte SHA-256 (CryptoAPI de Windows, advapi32). */
#ifndef MP_SHA256_H
#define MP_SHA256_H

#include <windows.h>
#include <wincrypt.h>
#include <stdio.h>

/* Écrit l'empreinte en hexadécimal minuscule. Retourne 0 si OK. */
static inline int sha256_hex(const void* data, size_t len, char out[65])
{
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    BYTE h[32];
    DWORD hl = sizeof(h);
    int rc = -1;
    out[0] = 0;
    if (!CryptAcquireContextW(&prov, NULL, NULL, PROV_RSA_AES,
                              CRYPT_VERIFYCONTEXT))
        return -1;
    if (CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
        if (len <= 0xffffffffu &&
            CryptHashData(hash, (const BYTE*)data, (DWORD)len, 0) &&
            CryptGetHashParam(hash, HP_HASHVAL, h, &hl, 0) && hl == 32) {
            for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", h[i]);
            rc = 0;
        }
        CryptDestroyHash(hash);
    }
    CryptReleaseContext(prov, 0);
    return rc;
}

#endif /* MP_SHA256_H */
