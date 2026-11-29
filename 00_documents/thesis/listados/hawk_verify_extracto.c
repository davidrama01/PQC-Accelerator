/* Extracto documental de hawk_verify.c.
   Se resumen las copias, conversiones y bucles mediante comentarios.
   No compilable: se omiten includes y declaraciones de buffers. */

int hawk_verify(const uint8_t *sig,
                size_t sig_len,
                const uint8_t *pub,
                size_t pub_len,
                const uint8_t *message,
                size_t message_len)
{
    uint32_t error;
    uint8_t *message_hpub;
    if (sig == NULL || pub == NULL ||
        (message == NULL && message_len != 0U) ||
        message_len > SIZE_MAX - HAWK_HPUB_BYTES) {
        return -1;
    }
    if (DecodeSignature(salt, s1, sig, sig_len) != 0 ||
        DecodePublic(q00, q01, pub, pub_len) != 0) {
        return 0;
    }
    shake256(hpub, sizeof hpub, pub, pub_len);
    message_hpub = malloc(message_len + sizeof hpub);
    if (message_hpub == NULL) {
        return -2;
    }
    /* Concatenar message || hpub en message_hpub. */
    shake256(message_hash, sizeof message_hash,
              message_hpub, message_len + sizeof hpub);
    free(message_hpub);
    /* Concatenar message_hash || salt en hash_salt. */
    shake256(h, sizeof h, hash_salt, sizeof hash_salt);
    /* Separar h en h0 y h1; empaquetar h0 en palabras de 32 bits.
       Extraer los bits de h1 y calcular w1 = h1 - 2*s1. */
    if (HawkFpgaVerify(h0, q00, q01, w1, &error) != 0) {
        return -3;
    }
    return error == 0U ? 1 : 0;
}
