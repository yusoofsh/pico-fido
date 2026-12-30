/*
 * This file is part of the Pico FIDO distribution (https://github.com/polhenarejos/pico-fido).
 * Copyright (c) 2022 Pol Henarejos.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "picokeys.h"
#include "button.h"
#include "fido.h"
#include "led/led.h"
#include "serial.h"
#include "apdu.h"
#include "ctap.h"
#include "files.h"
#include "usb.h"
#include "random.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/sha256.h"
#if defined(USB_ITF_CCID)
#include "ccid/ccid.h"
#endif
#if defined(PICO_PLATFORM)
#include "bsp/board.h"
#endif
#include <math.h>
#include "management.h"
#include "object_authorization.h"
#include "hid/ctap_hid.h"
#include "ctap2_cbor.h"
#include "credential.h"
#include "version.h"
#include "crypto_utils.h"
#include "otp.h"
#include "puf.h"
#include "event.h"
#if defined(ENABLE_EMULATION)
#include "usb/emulation/button_emul.h"
#endif

extern char *rp_id;
extern size_t rp_id_len;
extern uint8_t current_fido_operation;

static int fido_unload(void);

bool fido_curve_is_enabled(uint32_t curve) {
#ifndef ENABLE_EMULATION
    return fido_curve_enabled_by_mask(phy_data.enabled_curves, phy_data.enabled_curves_present, curve);
#else
    (void)curve;
    return true;
#endif
}

bool fido_mldsa_alg_is_enabled(int alg) {
    if (alg == FIDO2_ALG_MLDSA44) {
        return fido_curve_is_enabled(PHY_ALG_MLDSA44);
    }
    if (alg == FIDO2_ALG_MLDSA65) {
        return fido_curve_is_enabled(PHY_ALG_MLDSA65);
    }
    if (alg == FIDO2_ALG_MLDSA87) {
        return fido_curve_is_enabled(PHY_ALG_MLDSA87);
    }
    return false;
}

pinUvAuthToken_t paut = { 0 };
persistentPinUvAuthToken_t ppaut = { 0 };

uint8_t keydev_dec[32];
bool has_keydev_dec = false;
bool keydev_unlocked = false;
uint8_t session_pin[32] = { 0 };

const uint8_t fido_aid[] = {
    8,
    0xA0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01
};

const uint8_t fido_aid_backup[] = {
    8,
    0xB0, 0x00, 0x00, 0x06, 0x47, 0x2F, 0x00, 0x01
};

const uint8_t atr_fido[] = {
    23,
    0x3b, 0xfd, 0x13, 0x00, 0x00, 0x81, 0x31, 0xfe, 0x15, 0x80, 0x73, 0xc0, 0x21, 0xc0, 0x57, 0x59,
    0x75, 0x62, 0x69, 0x4b, 0x65, 0x79, 0x40
};

uint8_t certdev_sha256[32] = { 0 };

static uint8_t fido_get_version_major(void) {
    return PICO_FIDO_VERSION_MAJOR;
}
static uint8_t fido_get_version_minor(void) {
    return PICO_FIDO_VERSION_MINOR;
}

static int fido_select(app_t *a, uint8_t force) {
    if (cap_supported(CAP_FIDO2)) {
        if (force) {
            init_fido();
        }
        a->process_apdu = fido_process_apdu;
        a->unload = fido_unload;
        return PICOKEYS_OK;
    }
    return PICOKEYS_ERR_FILE_NOT_FOUND;
}

extern uint8_t (*get_version_major)(void);
extern uint8_t (*get_version_minor)(void);

INITIALIZER ( fido_ctor ) {
#if defined(USB_ITF_CCID) || defined(ENABLE_EMULATION)
    ccid_atr = atr_fido;
#endif
    get_version_major = fido_get_version_major;
    get_version_minor = fido_get_version_minor;
    register_app(fido_select, fido_aid);
    register_app(fido_select, fido_aid_backup);
}

static int fido_unload(void) {
    fido_object_authorization_session_invalidate();
    return PICOKEYS_OK;
}

mbedtls_ecp_group_id fido_curve_to_mbedtls(int curve) {
    if (curve == FIDO2_CURVE_P256) {
        return MBEDTLS_ECP_DP_SECP256R1;
    }
    else if (curve == FIDO2_CURVE_P384) {
        return MBEDTLS_ECP_DP_SECP384R1;
    }
    else if (curve == FIDO2_CURVE_P521) {
        return MBEDTLS_ECP_DP_SECP521R1;
    }
    else if (curve == FIDO2_CURVE_P256K1) {
        return MBEDTLS_ECP_DP_SECP256K1;
    }
    else if (curve == FIDO2_CURVE_X25519) {
        return MBEDTLS_ECP_DP_CURVE25519;
    }
    else if (curve == FIDO2_CURVE_X448) {
        return MBEDTLS_ECP_DP_CURVE448;
    }
#ifdef MBEDTLS_EDDSA_C
    else if (curve == FIDO2_CURVE_ED25519) {
        return MBEDTLS_ECP_DP_ED25519;
    }
    else if (curve == FIDO2_CURVE_ED448) {
        return MBEDTLS_ECP_DP_ED448;
    }
#endif
    else if (curve == FIDO2_CURVE_BP256R1) {
        return MBEDTLS_ECP_DP_BP256R1;
    }
    else if (curve == FIDO2_CURVE_BP384R1) {
        return MBEDTLS_ECP_DP_BP384R1;
    }
    else if (curve == FIDO2_CURVE_BP512R1) {
        return MBEDTLS_ECP_DP_BP512R1;
    }
    return MBEDTLS_ECP_DP_NONE;
}
int mbedtls_curve_to_fido(mbedtls_ecp_group_id id) {
    if (id == MBEDTLS_ECP_DP_SECP256R1) {
        return FIDO2_CURVE_P256;
    }
    else if (id == MBEDTLS_ECP_DP_SECP384R1) {
        return FIDO2_CURVE_P384;
    }
    else if (id == MBEDTLS_ECP_DP_SECP521R1) {
        return FIDO2_CURVE_P521;
    }
    else if (id == MBEDTLS_ECP_DP_SECP256K1) {
        return FIDO2_CURVE_P256K1;
    }
    else if (id == MBEDTLS_ECP_DP_CURVE25519) {
        return FIDO2_CURVE_X25519;
    }
    else if (id == MBEDTLS_ECP_DP_CURVE448) {
        return FIDO2_CURVE_X448;
    }
#ifdef MBEDTLS_EDDSA_C
    else if (id == MBEDTLS_ECP_DP_ED25519) {
        return FIDO2_CURVE_ED25519;
    }
    else if (id == MBEDTLS_ECP_DP_ED448) {
        return FIDO2_CURVE_ED448;
    }
#endif
    return 0;
}

int fido_load_key(int curve, const uint8_t *cred_id, mbedtls_ecp_keypair *key) {
    mbedtls_ecp_group_id mbedtls_curve = fido_curve_to_mbedtls(curve);
    if (mbedtls_curve == MBEDTLS_ECP_DP_NONE) {
        return CTAP2_ERR_UNSUPPORTED_ALGORITHM;
    }
    uint8_t key_path[KEY_PATH_LEN];
    memcpy(key_path, cred_id, KEY_PATH_LEN);
    uint32_t key_path_first = 0x80000000u | 10022u;
    memcpy(key_path, &key_path_first, sizeof(key_path_first));
    for (size_t i = 1; i < KEY_PATH_ENTRIES; i++) {
        uint32_t part = 0;
        memcpy(&part, key_path + i * sizeof(uint32_t), sizeof(part));
        part |= 0x80000000u;
        memcpy(key_path + i * sizeof(uint32_t), &part, sizeof(part));
    }
    return derive_key(NULL, false, key_path, mbedtls_curve, key);
}

static int x509_create_cert(mbedtls_ecdsa_context *ecdsa, uint8_t *buffer, size_t buffer_size) {
    mbedtls_x509write_cert ctx;
    mbedtls_x509write_crt_init(&ctx);
    mbedtls_x509write_crt_set_version(&ctx, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_validity(&ctx, "20220901000000", "20720831235959");
    mbedtls_x509write_crt_set_issuer_name(&ctx, "C=ES,O=Pico HSM,CN=Pico FIDO");
    mbedtls_x509write_crt_set_subject_name(&ctx, "C=ES,O=Pico HSM,CN=Pico FIDO");
    uint8_t serial[16];
    random_fill_buffer(BYTE_ARRAY(serial, sizeof(serial)));
    mbedtls_x509write_crt_set_serial_raw(&ctx, serial, sizeof(serial));
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    key.pk_info = mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY);
    key.pk_ctx = ecdsa;
    mbedtls_x509write_crt_set_subject_key(&ctx, &key);
    mbedtls_x509write_crt_set_issuer_key(&ctx, &key);
    mbedtls_x509write_crt_set_md_alg(&ctx, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_basic_constraints(&ctx, 0, 0);
    mbedtls_x509write_crt_set_subject_key_identifier(&ctx);
    mbedtls_x509write_crt_set_authority_key_identifier(&ctx);
    mbedtls_x509write_crt_set_key_usage(&ctx,
                                        MBEDTLS_X509_KU_DIGITAL_SIGNATURE |
                                        MBEDTLS_X509_KU_KEY_CERT_SIGN);
    int ret = mbedtls_x509write_crt_der(&ctx, buffer, buffer_size, random_fill_iterator, NULL);
    mbedtls_x509write_crt_free(&ctx);
    /* pk cannot be freed, as it is freed later */
    //mbedtls_pk_free(&key);
    return ret;
}

// EF_KEY_DEV format bit: the inner CBC layer uses a key mixed from kbase and
// the SRAM PUF root key instead of kbase alone, so a flash dump of this chip
// no longer holds everything needed to recover the device key.
#define KEYDEV_FORMAT_PUF 0x10

static int keydev_inner(bool encrypt, bool puf_bound, uint8_t data[32]) {
    uint8_t kbase[32], kek[32];
    derive_kbase(kbase);
    int ret = PICOKEYS_OK;
    if (!puf_bound) {
        memcpy(kek, kbase, sizeof(kek));
    }
    else if (puf_key == NULL ||
             mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), kbase, sizeof(kbase), puf_key, PUF_ROOT_KEY_SIZE,
                          (const uint8_t *)"PIPICO/KEYDEV/PUF", 17, kek, sizeof(kek)) != 0) {
        ret = PICOKEYS_EXEC_ERROR;
    }
    if (ret == PICOKEYS_OK) {
        ret = encrypt ? aes_encrypt(CONST_BYTE_ARRAY(kek, 32), pico_serial_hash, PICOKEYS_AES_MODE_CBC, BYTE_ARRAY(data, 32))
                      : aes_decrypt(CONST_BYTE_ARRAY(kek, 32), pico_serial_hash, PICOKEYS_AES_MODE_CBC, BYTE_ARRAY(data, 32));
    }
    mbedtls_platform_zeroize(kbase, sizeof(kbase));
    mbedtls_platform_zeroize(kek, sizeof(kek));
    return ret;
}

// Persist the plaintext device key: PUF-bound whenever the PUF key is
// available, and wrapped under pin_token (formats 0x03/0x13) when given.
static int keydev_store(const uint8_t keydev[32], const uint8_t *pin_token) {
    const uint8_t puf_bit = puf_key != NULL ? KEYDEV_FORMAT_PUF : 0;
    uint8_t inner[32], out[61];
    size_t len = 33;
    memcpy(inner, keydev, sizeof(inner));
    int ret = keydev_inner(true, puf_bit != 0, inner);
    if (ret == PICOKEYS_OK && pin_token != NULL) {
        out[0] = puf_bit | 0x03;
        ret = encrypt_with_aad(pin_token, CONST_BYTE_ARRAY(inner, 32), 2, out + 1);
        len = 61;
    }
    else if (ret == PICOKEYS_OK) {
        out[0] = puf_bit | 0x01;
        memcpy(out + 1, inner, 32);
    }
    if (ret == PICOKEYS_OK) {
        ret = file_put_data(ef_keydev, CONST_BYTE_ARRAY(out, len));
        flash_commit();
    }
    mbedtls_platform_zeroize(inner, sizeof(inner));
    mbedtls_platform_zeroize(out, sizeof(out));
    return ret;
}

int load_keydev(uint8_t key[32]) {
    bool pin_wrapped = false;

    if (has_keydev_dec == false && !file_has_data(ef_keydev)) {
        return PICOKEYS_ERR_MEMORY_FATAL;
    }

    if (has_keydev_dec == true) {
        memcpy(key, keydev_dec, sizeof(keydev_dec));
    }
    else {
        uint32_t fid_size = file_get_size(ef_keydev);
        if (fid_size == 32) {
            memcpy(key, file_get_data(ef_keydev), 32);
            if (otp_key_1 && aes_decrypt(CONST_BYTE_ARRAY(otp_key_1, 32), NULL, PICOKEYS_AES_MODE_CBC, BYTE_ARRAY(key, 32)) != PICOKEYS_OK) {
                return PICOKEYS_EXEC_ERROR;
            }
        }
        else if (fid_size == 33 || fid_size == 61) {
            uint8_t format = *file_get_data(ef_keydev);
            const bool puf_bound = (format & KEYDEV_FORMAT_PUF) != 0;
            if (format == 0x01 || format == 0x02 || format == 0x03 || format == 0x11 || format == 0x13) { // Format indicator
                if (format == 0x02 || format == 0x03 || format == 0x13) {
                    pin_wrapped = true;
                    uint8_t tmp_key[61], version = format == 0x02 ? 1 : 2;
                    memcpy(tmp_key, file_get_data(ef_keydev), sizeof(tmp_key));
                    int ret = decrypt_with_aad(session_pin, CONST_BYTE_ARRAY(tmp_key + 1, 60), version, key);
                    if (ret != PICOKEYS_OK) {
                        return PICOKEYS_EXEC_ERROR;
                    }
                    if (format == 0x02) {
                        tmp_key[0] = 0x03;
                        ret = encrypt_with_aad(session_pin, CONST_BYTE_ARRAY(key, 32), 2, tmp_key + 1);
                        if (ret != PICOKEYS_OK) {
                            mbedtls_platform_zeroize(tmp_key, sizeof(tmp_key));
                            return PICOKEYS_EXEC_ERROR;
                        }
                        file_put_data(ef_keydev, CONST_BYTE_ARRAY(tmp_key, sizeof(tmp_key)));
                        flash_commit();
                    }
                    mbedtls_platform_zeroize(tmp_key, sizeof(tmp_key));
                }
                else {
                    memcpy(key, file_get_data(ef_keydev) + 1, 32);
                }
                if (keydev_inner(false, puf_bound, key) != PICOKEYS_OK) {
                    mbedtls_platform_zeroize(key, 32);
                    return PICOKEYS_EXEC_ERROR;
                }
                if (!puf_bound && puf_key != NULL && keydev_store(key, pin_wrapped ? session_pin : NULL) != PICOKEYS_OK) {
                    printf("WARN: keydev not yet bound to the SRAM PUF\n");
                }
            }
            else {
                return PICOKEYS_EXEC_ERROR;
            }
        }
    }

    if (pin_wrapped && !keydev_unlocked) {
        keydev_unlocked = true;
        // Startup migration can run before a PIN-protected key is available.
        credential_migrate_rp_secure();
    }
    return PICOKEYS_OK;
}

int verify_key(const uint8_t *appId, const uint8_t *keyHandle, mbedtls_ecp_keypair *key) {
    for (size_t i = 0; i < KEY_PATH_ENTRIES; i++) {
        uint32_t k = 0;
        memcpy(&k, &keyHandle[i * sizeof(uint32_t)], sizeof(k));
        if (!(k & 0x80000000)) {
            return -1;
        }
    }
    mbedtls_ecdsa_context ctx;
    if (key == NULL) {
        mbedtls_ecdsa_init(&ctx);
        key = &ctx;
        if (derive_key(appId, false, (uint8_t *) keyHandle, MBEDTLS_ECP_DP_SECP256R1, &ctx) != 0) {
            mbedtls_ecdsa_free(&ctx);
            return -3;
        }
    }
    uint8_t hmac[32], d[32];
    size_t olen = 0;
    int ret = mbedtls_ecp_write_key_ext(key, &olen, d, sizeof(d));
    if (key == &ctx) {
        mbedtls_ecdsa_free(&ctx);
    }
    if (ret != 0) {
        return -2;
    }
    uint8_t key_base[CTAP_APPID_SIZE + KEY_PATH_LEN];
    memcpy(key_base, appId, CTAP_APPID_SIZE);
    memcpy(key_base + CTAP_APPID_SIZE, keyHandle, KEY_PATH_LEN);
    ret = mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), d, 32, key_base, sizeof(key_base), hmac);
    mbedtls_platform_zeroize(d, sizeof(d));
    return mbedtls_ct_memcmp(keyHandle + KEY_PATH_LEN, hmac, sizeof(hmac));
}

/* Reduce a derived scalar modulo the group order (short-Weierstrass only).
 *
 * mbedtls_ecp_read_key() rejects scalars >= n. For the NIST curves that is
 * negligible (n is within 2^-32 of 2^bits), but the Brainpool orders are about
 * 0.66 * 2^bits, so roughly a third of the HKDF-derived scalars were rejected
 * and credential creation failed. Reducing here keeps the derivation
 * deterministic: scalars that already fit are left unchanged. */
static int ec_reduce_scalar(const mbedtls_ecp_group *grp, uint8_t *buf, size_t len) {
    mbedtls_mpi d;
    int ret;
    mbedtls_mpi_init(&d);
    ret = mbedtls_mpi_read_binary(&d, buf, len);
    if (ret == 0) {
        ret = mbedtls_mpi_mod_mpi(&d, &d, &grp->N);
    }
    if (ret == 0 && mbedtls_mpi_cmp_int(&d, 0) == 0) {
        ret = mbedtls_mpi_lset(&d, 1);
    }
    if (ret == 0) {
        ret = mbedtls_mpi_write_binary(&d, buf, len);
    }
    mbedtls_mpi_free(&d);
    return ret;
}

int derive_key(const uint8_t *app_id, bool new_key, uint8_t *key_handle, int curve, mbedtls_ecp_keypair *key) {
    uint8_t outk[67] = { 0 }; //SECP521R1 key is 66 bytes length
    int r = 0;
    memset(outk, 0, sizeof(outk));
    if ((r = load_keydev(outk)) != PICOKEYS_OK) {
        printf("Error loading keydev: %d\n", r);
        return r;
    }
    const mbedtls_md_info_t *md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    for (size_t i = 0; i < KEY_PATH_ENTRIES; i++) {
        if (new_key == true) {
            uint32_t val = 0;
            random_fill_buffer(BYTE_ARRAY((uint8_t *)&val, sizeof(val)));
            val |= 0x80000000;
            memcpy(&key_handle[i * sizeof(uint32_t)], &val, sizeof(uint32_t));
        }
        r = mbedtls_hkdf(md_info, &key_handle[i * sizeof(uint32_t)], sizeof(uint32_t), outk, 32, outk + 32, 32, outk, sizeof(outk));
        if (r != 0) {
            mbedtls_platform_zeroize(outk, sizeof(outk));
            return r;
        }
    }
    if (new_key == true) {
        uint8_t key_base[CTAP_APPID_SIZE + KEY_PATH_LEN];
        memcpy(key_base, app_id, CTAP_APPID_SIZE);
        memcpy(key_base + CTAP_APPID_SIZE, key_handle, KEY_PATH_LEN);
        if ((r = mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), outk, 32, key_base, sizeof(key_base), key_handle + 32)) != 0) {
            mbedtls_platform_zeroize(outk, sizeof(outk));
            return r;
        }
    }
    if (key != NULL) {
        r = mbedtls_ecp_group_load(&key->grp, curve);
        if (r != 0) {
            mbedtls_platform_zeroize(outk, sizeof(outk));
            return r;
        }
        const mbedtls_ecp_curve_info *cinfo = mbedtls_ecp_curve_info_from_grp_id(curve);
        if (cinfo == NULL) {
            return 1;
        }
        if (cinfo->bit_size % 8 != 0) {
            outk[0] >>= 8 - (cinfo->bit_size % 8);
        }
        const size_t klen = (size_t)((cinfo->bit_size + 7) / 8);
        /* Edwards and Montgomery keys are not scalars modulo the group order. */
        if (mbedtls_ecp_get_type(&key->grp) == MBEDTLS_ECP_TYPE_SHORT_WEIERSTRASS && (r = ec_reduce_scalar(&key->grp, outk, klen)) != 0) {
            mbedtls_platform_zeroize(outk, sizeof(outk));
            return r;
        }
        r = mbedtls_ecp_read_key(curve, key, outk, klen);
        mbedtls_platform_zeroize(outk, sizeof(outk));
        if (r != 0) {
            return r;
        }
        return mbedtls_ecp_keypair_calc_public(key, random_fill_iterator, NULL);
    }
    mbedtls_platform_zeroize(outk, sizeof(outk));
    return r;
}

int encrypt_keydev_f1(const uint8_t keydev[32]) {
    return keydev_store(keydev, NULL);
}

int scan_files_fido(void) {
    ef_keydev = file_search_by_fid(EF_KEY_DEV, NULL, SPECIFY_EF);
    ef_keydev_enc = file_search_by_fid(EF_KEY_DEV_ENC, NULL, SPECIFY_EF);
    ef_vault_key = file_search_by_fid(EF_VAULT_KEY, NULL, SPECIFY_EF);
    if (ef_keydev) {
        if (!file_has_data(ef_keydev) && !file_has_data(ef_keydev_enc)) {
            printf("KEY DEVICE is empty. Generating SECP256R1 curve...");
            mbedtls_ecdsa_context ecdsa;
            mbedtls_ecdsa_init(&ecdsa);
            int ret = mbedtls_ecdsa_genkey(&ecdsa, MBEDTLS_ECP_DP_SECP256R1, random_fill_iterator, NULL);
            if (ret != 0) {
                mbedtls_ecdsa_free(&ecdsa);
                return ret;
            }
            uint8_t keydev[32] = {0};
            size_t key_size = 0;
            ret = mbedtls_ecp_write_key_ext(&ecdsa, &key_size, keydev, sizeof(keydev));
            if (ret != 0 || key_size != 32) {
                mbedtls_platform_zeroize(keydev, sizeof(keydev));
                mbedtls_ecdsa_free(&ecdsa);
                return ret != 0 ? ret : PICOKEYS_EXEC_ERROR;
            }
            encrypt_keydev_f1(keydev);
            mbedtls_platform_zeroize(keydev, sizeof(keydev));
            mbedtls_ecdsa_free(&ecdsa);
            if (ret != PICOKEYS_OK) {
                return ret;
            }
            printf(" done!\n");
        }
    }
    else {
        printf("FATAL ERROR: KEY DEV not found in memory!\r\n");
    }
    ef_certdev = file_search_by_fid(EF_EE_DEV, NULL, SPECIFY_EF);
    if (ef_certdev) {
        if (!file_has_data(ef_certdev)) {
            uint8_t cert[2048], outk[32];
            memset(outk, 0, sizeof(outk));
            int ret = 0;
            if ((ret = load_keydev(outk)) != 0) {
                return ret;
            }
            mbedtls_ecdsa_context key;
            mbedtls_ecdsa_init(&key);
            ret = mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, &key, outk, sizeof(outk));
            if (ret != 0) {
                mbedtls_ecdsa_free(&key);
                return ret;
            }
            ret = mbedtls_ecp_keypair_calc_public(&key, random_fill_iterator, NULL);
            if (ret != 0) {
                mbedtls_ecdsa_free(&key);
                return ret;
            }
            ret = x509_create_cert(&key, cert, sizeof(cert));
            mbedtls_ecdsa_free(&key);
            if (ret <= 0) {
                return ret;
            }
            file_put_data(ef_certdev, CONST_BYTE_ARRAY(cert + sizeof(cert) - ret, ret));
        }
        uint8_t *cert_data = file_get_data(ef_certdev);
        size_t cert_size = file_get_size(ef_certdev);
        mbedtls_sha256(cert_data, cert_size, certdev_sha256, 0);
    }
    else {
        printf("FATAL ERROR: CERT DEV not found in memory!\r\n");
    }
    ef_counter = file_search_by_fid(EF_COUNTER, NULL, SPECIFY_EF);
    if (ef_counter) {
        if (!file_has_data(ef_counter)) {
            uint32_t v = 0;
            file_put_data(ef_counter, CONST_BYTE_ARRAY((uint8_t *)&v, sizeof(v)));
        }
    }
    else {
        printf("FATAL ERROR: Global counter not found in memory!\r\n");
    }
    ef_pin = file_search_by_fid(EF_PIN, NULL, SPECIFY_EF);
    ef_pin_admin = file_search_by_fid(EF_PIN_ADMIN, NULL, SPECIFY_EF);
    ef_authtoken = file_search_by_fid(EF_AUTHTOKEN, NULL, SPECIFY_EF);
    if (ef_authtoken) {
        if (!file_has_data(ef_authtoken)) {
            uint8_t t[32];
            random_fill_buffer(BYTE_ARRAY(t, sizeof(t)));
            file_put_data(ef_authtoken, CONST_BYTE_ARRAY(t, sizeof(t)));
        }
        paut.data = file_get_data(ef_authtoken);
        paut.len = file_get_size(ef_authtoken);
    }
    else {
        printf("FATAL ERROR: Auth Token not found in memory!\r\n");
    }
    file_t *ef_pauthtoken = file_search_by_fid(EF_PAUTHTOKEN, NULL, SPECIFY_EF);
    if (ef_pauthtoken) {
        if (!file_has_data(ef_pauthtoken)) {
            uint8_t t[32];
            random_fill_buffer(BYTE_ARRAY(t, sizeof(t)));
            file_put_data(ef_pauthtoken, CONST_BYTE_ARRAY(t, sizeof(t)));
        }
        ppaut.data = file_get_data(ef_pauthtoken);
        ppaut.len = file_get_size(ef_pauthtoken);
    }
    else {
        printf("FATAL ERROR: Persistent Auth Token not found in memory!\r\n");
    }
    ef_largeblob = file_search_by_fid(EF_LARGEBLOB, NULL, SPECIFY_EF);
    if (!file_has_data(ef_largeblob)) {
        file_put_data(ef_largeblob, CONST_BYTE_ARRAY((const uint8_t *)"\x80\x76\xbe\x8b\x52\x8d\x00\x75\xf7\xaa\xe9\x8d\x6f\xa5\x7a\x6d\x3c", 17));
    }
    file_t *ef_dev_state = file_search_by_fid(EF_DEV_STATE, NULL, SPECIFY_EF);
    if (!file_has_data(ef_dev_state)) {
        file_put_data(ef_dev_state, CONST_BYTE_ARRAY(random_bytes_get(32), 32));
    }

    flash_commit();
    return PICOKEYS_OK;
}

void scan_all(void) {
    // Storage-locked boots scan nothing: no bounds were published and every
    // write would be refused anyway (mirrors the startup skip in main()).
    if (low_flash_storage_locked()) {
        return;
    }
    //file_scan_flash();
    scan_files_fido();
}

void init_fido(void) {
    fido_object_authorization_session_invalidate();
    keydev_unlocked = false;
    scan_all();
    credential_migrate_rp_secure();
#ifdef ENABLE_OTP_APP
    init_otp();
#endif
}

int wait_button_pressed(void) {
    uint32_t timeout_seconds = button_timeout_seconds();
#ifdef FORCE_BUTTON_WAIT
    /* Pipico UP policy: a configured timeout of 0 (the fresh-device
       default) still waits for a real BOOT press, up to the 300 s WebAuthn
       ceremony window. */
    if (timeout_seconds == 0) {
        timeout_seconds = FORCE_BUTTON_WAIT_DEFAULT_TIMEOUT_SECONDS;
    }
#endif
    return wait_button_pressed_timeout(timeout_seconds);
}

int wait_button_pressed_timeout(uint32_t timeout_seconds) {
    // This core runs button_task(), so waiting here would deadlock USB processing.
#if defined(PICO_PLATFORM)
    if (get_core_num() == 0) {
        return 1;
    }
#elif defined(ESP_PLATFORM)
    if (xTaskGetCurrentTaskHandle() == hcore0) {
        return 1;
    }
#endif
    if (timeout_seconds != 0 || force_button_wait) {
        uint8_t operation = current_fido_operation;
        event_field_t fields[2];
        size_t fields_len = 0;
        if (current_fido_operation != OP_NONE) {
            fields[fields_len++] = (event_field_t){ TLV_OPERATION, CONST_BYTE_ARRAY(&operation, sizeof(operation)) };
        }
        if (rp_id != NULL && rp_id_len > 0) {
            fields[fields_len++] = (event_field_t){ TLV_RPID, CONST_BYTE_ARRAY((const uint8_t *)rp_id, rp_id_len) };
        }
        event_send(OP_USER_PRESENCE, RC_NONE, fields, fields_len);
    }
    uint32_t val = EV_PRESS_BUTTON_WITH_TIMEOUT(timeout_seconds);
#if defined(PICO_PLATFORM) || defined(ESP_PLATFORM)
    queue_try_add(&card_to_usb_q, &val);
    do {
        queue_remove_blocking(&usb_to_card_q, &val);
    } while (val != EV_BUTTON_PRESSED && val != EV_BUTTON_TIMEOUT && val != EV_BUTTON_CANCELLED);
#elif defined(ENABLE_EMULATION)
    /* Auto mode (no control file, or the `auto` command) is the plain
       upstream emulation: the wait completes immediately, exactly as the
       baseline does. Controlled modes (usb/emulation/button_emul.h) run a
       real wait. */
    if (!emul_button_auto()) {
        if (timeout_seconds == 0 && !force_button_wait) {
            /* Mirrors the firmware rule: an unforced zero timeout completes
               without a wait. */
        }
        else if (emul_button_on_main_thread()) {
            /* Under emulation the CCID and keyboard-HID transports are
               served by the main-loop thread; blocking on usb_to_card_q
               from here would deadlock the very loop that must dispatch
               the button events. The emulated button is polled locally
               instead (still bounded by the timeout). */
            return emul_button_wait_local(timeout_seconds == 0
                ? FORCE_BUTTON_WAIT_DEFAULT_TIMEOUT_SECONDS * 1000u
                : timeout_seconds * 1000u);
        }
        else {
            queue_try_add(&card_to_usb_q, &val);
            do {
                queue_remove_blocking(&usb_to_card_q, &val);
            } while (val != EV_BUTTON_PRESSED && val != EV_BUTTON_TIMEOUT && val != EV_BUTTON_CANCELLED);
        }
    }
#endif
    if (val == EV_BUTTON_TIMEOUT) {
        return 1;
    }
    else if (val == EV_BUTTON_CANCELLED) {
        return 2;
    }
    return 0;
}

uint32_t user_present_time_limit = 0;

static bool check_user_presence_internal(uint32_t timeout_seconds, bool honor_force) {
    (void) honor_force;
    if (user_present_time_limit == 0 || user_present_time_limit + TRANSPORT_TIME_LIMIT < board_millis()) {
        bool previous_force_button_wait = force_button_wait;
#ifdef FORCE_BUTTON_WAIT
        if (honor_force) {
            force_button_wait = true;
        }
#endif
        int ret = wait_button_pressed_timeout(timeout_seconds);
        force_button_wait = previous_force_button_wait;
        if (ret > 0) {
            return false;
        }
        //user_present_time_limit = board_millis();
    }
    return true;
}

bool check_user_presence(void) {
    return check_user_presence_internal(button_timeout_seconds(), true);
}

bool check_user_presence_for_credential(bool require_button) {
    uint32_t timeout_seconds = require_button ? button_timeout_seconds() : 0;
#if defined(FORCE_BUTTON_WAIT) && !defined(ENABLE_EMULATION)
    return check_user_presence_internal(timeout_seconds, require_button);
#else
    return check_user_presence_internal(timeout_seconds, false);
#endif
}

void fido_led_3_blinks(void) {
#ifndef ENABLE_EMULATION
    led_blink_n_times(3, LED_COLOR_GREEN, 100, 100);
#endif
}

uint32_t get_sign_counter(void) {
    uint8_t *caddr = file_get_data(ef_counter);
    return get_uint32_le(caddr);
}

int bump_sign_counter(uint32_t *counter) {
    if (counter == NULL || ef_counter == NULL || !file_has_data(ef_counter) || file_get_size(ef_counter) != sizeof(uint32_t)) {
        return PICOKEYS_ERR_FILE_NOT_FOUND;
    }
    uint32_t next = get_sign_counter() + 1;
    int ret = file_put_data(ef_counter, CONST_BYTE_ARRAY((uint8_t *)&next, sizeof(next)));
    if (ret != PICOKEYS_OK) {
        return ret;
    }
    flash_commit();
    *counter = next;
    return PICOKEYS_OK;
}

uint8_t get_opts(void) {
    file_t *ef = file_search_by_fid(EF_OPTS, NULL, SPECIFY_EF);
    if (file_has_data(ef)) {
        return *file_get_data(ef);
    }
    return 0;
}

void set_opts(uint8_t opts) {
    file_t *ef = file_search_by_fid(EF_OPTS, NULL, SPECIFY_EF);
    file_put_data(ef, CONST_BYTE_ARRAY(&opts, sizeof(uint8_t)));
    flash_commit();
}

int dev_state_update(dev_state_t state) {
    file_t *ef_dev_state = file_search_by_fid(EF_DEV_STATE, NULL, SPECIFY_EF);
    if (!ef_dev_state) {
        return PICOKEYS_ERR_FILE_NOT_FOUND;
    }
    if (file_get_size(ef_dev_state) == 32) {
        uint8_t dev_state[32] = {0};
        memcpy(dev_state, file_get_data(ef_dev_state), 32);
        if (state & DEV_STATE_DEV_ID) {
            random_fill_buffer(BYTE_ARRAY(dev_state, 16));
        }
        else if (state & DEV_STATE_CRED_STATE) {
            random_fill_buffer(BYTE_ARRAY(dev_state + 16, 16));
        }
        file_put_data(ef_dev_state, CONST_BYTE_ARRAY(dev_state, 32));
    }
    else {
        file_put_data(ef_dev_state, CONST_BYTE_ARRAY(random_bytes_get(32), 32));
    }
    flash_commit();
    return PICOKEYS_OK;
}

#define CTAP_CBOR 0x10

static int cmd_vendor(void) {
    uint8_t *old_buf = res_APDU;
    driver_init_hid();
    int ret = cbor_vendor(apdu.data, apdu.nc);
    res_APDU = old_buf;
    if (ret != 0) {
        if (ret < 0 || ret > UINT8_MAX) {
            return SW_EXEC_ERROR();
        }
        return set_res_sw(0x64, (uint8_t)ret);
    }
    res_APDU_size += 1;
    memcpy(res_APDU, ctap_resp->init.data, res_APDU_size);
    return SW_OK();
}

static int cmd_cbor(void) {
    uint8_t *old_buf = res_APDU;
    driver_init_hid();
    int ret = cbor_parse(0x90, apdu.data, apdu.nc);
    res_APDU = old_buf;
    if (ret != 0) {
        if (ret < 0 || ret > UINT8_MAX) {
            return SW_EXEC_ERROR();
        }
        return set_res_sw(0x64, (uint8_t)ret);
    }
    res_APDU_size += 1;
    memcpy(res_APDU, ctap_resp->init.data, res_APDU_size);
    return SW_OK();
}

static const cmd_t cmds[] = {
    { CTAP_REGISTER, cmd_register },
    { CTAP_AUTHENTICATE, cmd_authenticate },
    { CTAP_VERSION, cmd_version },
    { CTAP_CBOR, cmd_cbor },
    { 0x41, cmd_vendor },
    { 0x00, 0x0 }
};

bool fido_storage_locked_reject(bool is_discovery) {
    // One central storage-locked gate, checked at the application entry
    // points (cbor_parse, the FIDO/U2F APDU entries, OATH and OTP) before
    // any handler runs: while the storage is locked no bounds were
    // published, the auth-token files were never scanned and every flash
    // write is refused, so non-discovery requests must not reach the
    // handlers at all (they would fault on the absent token keys or report
    // false success). Discovery still answers: CTAP2 getInfo (both the
    // CTAPHID and the APDU/CCID transport), U2F version, CTAPHID
    // INIT/PING/WINK/CANCEL (handled before this dispatch) and app SELECT
    // (handled centrally in the SDK).
    return low_flash_storage_locked() && !is_discovery;
}

int fido_process_apdu(void) {
    // Storage-locked gate: only discovery is answered here (U2F VERSION and
    // CTAP2 getInfo); SELECT never reaches the per-app entry points (it is
    // central). CTAP2 requests other than getInfo are refused again behind
    // this gate, in cbor_parse.
    bool is_discovery = (INS(apdu) == CTAP_VERSION) ||
        (INS(apdu) == CTAP_CBOR && apdu.nc > 0 && apdu.data[0] == CTAP_GET_INFO);
    if (fido_storage_locked_reject(is_discovery)) {
        return SW_FILE_FULL(); // documented storage-locked SW (0x6A84)
    }
    if (CLA(apdu) != 0x00 && CLA(apdu) != 0x80) {
        return SW_CLA_NOT_SUPPORTED();
    }
    if (cap_supported(CAP_U2F)) {
        for (const cmd_t *cmd = cmds; cmd->ins != 0x00; cmd++) {
            if (cmd->ins == INS(apdu)) {
                int r = cmd->cmd_handler();
                return r;
            }
        }
    }
    return SW_INS_NOT_SUPPORTED();
}
