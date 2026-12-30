#pragma once
/* Manifest verifier. Only public key material is compiled in. */
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <monocypher-ed25519.h>
#include "ota_public_key.h"

#define OTA_VERIFY_MAX 512
#define OTA_VERSION_MAX 32
#define OTA_SIGNATURE_BYTES 64

/* Manifest is canonical ASCII. Verify the exact bytes (not parsed JSON).
 * The version is signed but anti-rollback and compatibility against the
 * installed release must be implemented independently by the installer. */
static int ota_parse_manifest(const uint8_t *m, size_t n,
                              char version[OTA_VERSION_MAX], uint8_t digest[64])
{
    static const char prefix[] = "LSC-OTA-1\nmodel=LSC_AK3918AV130\nversion=";
    static const char suffix[] = "\nsize=5242880\nsha512=";
    if (n < sizeof(prefix) - 1 || memcmp(m, prefix, sizeof(prefix) - 1))
        return -1;
    size_t i = sizeof(prefix) - 1, start = i;
    for (int component = 0; component < 3; ++component) {
        size_t first = i;
        while (i < n && m[i] >= '0' && m[i] <= '9') ++i;
        size_t digits = i - first;
        if (!digits || digits > 9 || (digits > 1 && m[first] == '0'))
            return -1;
        if (component < 2) {
            if (i >= n || m[i++] != '.') return -1;
        }
    }
    size_t vlen = i - start;
    if (vlen >= OTA_VERSION_MAX || n - i != sizeof(suffix) - 1 + 128 + 1 ||
        memcmp(m + i, suffix, sizeof(suffix) - 1) || m[n - 1] != '\n')
        return -1;
    memcpy(version, m + start, vlen);
    version[vlen] = '\0';
    i += sizeof(suffix) - 1;
    for (size_t j = 0; j < 64; ++j) {
        unsigned int byte = 0;
        for (int k = 0; k < 2; ++k) {
            unsigned char c = m[i++];
            unsigned int x;
            if (c >= '0' && c <= '9') x = c - '0';
            else if (c >= 'a' && c <= 'f') x = c - 'a' + 10;
            else return -1;
            byte = (byte << 4) | x;
        }
        digest[j] = (uint8_t)byte;
    }
    return 0;
}

static int ota_same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino &&
           a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec &&
           a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

/* Return 0 on success; 1 bad signature/manifest/digest; -1 I/O error.
 * Manifest must be checked before processing the larger image. */
static int ota_verify_fd(int fd, const uint8_t *body, size_t length,
                         char version[OTA_VERSION_MAX], struct stat *verified)
{
    uint8_t expected[64], actual[64], chunk[8192];
    struct stat before, after;
    if (length <= OTA_SIGNATURE_BYTES || length > OTA_VERIFY_MAX) return 1;
    const uint8_t *manifest = body + OTA_SIGNATURE_BYTES;
    size_t manifest_size = length - OTA_SIGNATURE_BYTES;
    if (crypto_ed25519_check(body, ota_public_key, manifest, manifest_size) != 0 ||
        ota_parse_manifest(manifest, manifest_size, version, expected) != 0)
        return 1;
    if (fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) ||
        before.st_uid != geteuid() || before.st_nlink != 1 ||
        (before.st_mode & 0777) != 0600 || before.st_size != 5242880)
        return -1;
    crypto_sha512_ctx ctx;
    crypto_sha512_init(&ctx);
    size_t remaining = 5242880;
    while (remaining) {
        ssize_t got = read(fd, chunk, remaining < sizeof(chunk) ? remaining : sizeof(chunk));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        crypto_sha512_update(&ctx, chunk, (size_t)got);
        remaining -= (size_t)got;
    }
    crypto_sha512_final(&ctx, actual);
    if (fstat(fd, &after) != 0 || !ota_same_file(&before, &after))
        return -1;
    /* The digest is public; no secret-dependent comparison. */
    if (memcmp(expected, actual, sizeof(actual))) return 1;
    *verified = after;
    return 0;
}
